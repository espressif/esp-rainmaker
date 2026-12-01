#include "theme.h"
#include "icons.h"
#include "lvgl.h"

// Press transition: fade bg + border + text colors. We deliberately do NOT
// include transform_scale because that forces LVGL to render the object
// to an offscreen layer the size of the object (~920KB for a card here)
// just to scale-blit it, and the allocator can't get a chunk that big.
static lv_style_transition_dsc_t s_press_trans;
static bool                      s_press_trans_ready = false;

// Border-only transitions: animating bg_color on a gradient tile re-renders
// the full gradient every frame and is visibly slow.
static const lv_style_prop_t TRANS_PROPS[] = {
    LV_STYLE_BORDER_COLOR,
    LV_STYLE_BORDER_WIDTH,
    0,
};

static const lv_style_transition_dsc_t *press_trans(void)
{
    if (!s_press_trans_ready) {
        lv_style_transition_dsc_init(&s_press_trans, TRANS_PROPS,
                                     lv_anim_path_ease_out, 140, 0, NULL);
        s_press_trans_ready = true;
    }
    return &s_press_trans;
}

// Click pulse: on every LV_EVENT_CLICKED we add LV_STATE_USER_1 to the
// object, then schedule its removal 350 ms later. Press visuals are bound
// to LV_STATE_USER_1 (in addition to LV_STATE_PRESSED) so quick taps
// produce a visible, lingering highlight regardless of how briefly the
// finger was actually on the screen.
#define PULSE_HOLD_MS 220

static void clear_pulse_cb(lv_timer_t *t)
{
    lv_obj_t *obj = lv_timer_get_user_data(t);
    if (obj && lv_obj_is_valid(obj)) {
        lv_obj_remove_state(obj, LV_STATE_USER_1);
    }
}

static void on_click_pulse(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_current_target_obj(e);
    lv_obj_add_state(obj, LV_STATE_USER_1);
    lv_timer_t *t = lv_timer_create(clear_pulse_cb, PULSE_HOLD_MS, obj);
    lv_timer_set_repeat_count(t, 1);
}

static void attach_pulse(lv_obj_t *obj)
{
    lv_obj_add_event_cb(obj, on_click_pulse, LV_EVENT_CLICKED, NULL);
}

// Vibrant accent palette (Material 3 dashboard tone).
#define DARK_FOR_GRAD       lv_color_hex(0x10131A)

void ui_theme_apply_root(lv_obj_t *root)
{
    // Solid background — gradients banded heavily under LV_COLOR_DEPTH_16
    // (RGB565 only had ~2 red / ~3 blue steps between the previous TOP/BOT
    // colours, so 720 vertical pixels rendered as visible horizontal stripes).
    lv_obj_set_style_bg_color(root, UI_COLOR_BG_TOP, 0);
    lv_obj_set_style_bg_grad_dir(root, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(root, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(root, &lv_font_montserrat_20, 0);
    lv_obj_set_style_pad_all(root, 32, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
}

void ui_theme_add_accent_strip(lv_obj_t *parent, lv_color_t accent)
{
    lv_obj_t *strip = lv_obj_create(parent);
    lv_obj_remove_style_all(strip);
    lv_obj_set_size(strip, LV_PCT(50), 4);
    lv_obj_align(strip, LV_ALIGN_TOP_LEFT, 0, 60);
    lv_obj_set_style_bg_color(strip, accent, 0);
    lv_obj_set_style_bg_opa(strip, 220, 0);
    lv_obj_set_style_radius(strip, 2, 0);
    lv_obj_remove_flag(strip, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(strip, LV_OBJ_FLAG_SCROLLABLE);
}

// Common helpers ------------------------------------------------------------

static void set_press_state(lv_obj_t *obj, lv_color_t pressed_bg, lv_color_t pressed_border, int pressed_border_w)
{
    // Both true PRESSED (finger down) and USER_1 (lingering pulse after click)
    // get the same visual treatment so tap feedback feels unified.
    lv_obj_set_style_bg_color(obj, pressed_bg, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(obj, pressed_border, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(obj, pressed_border_w, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(obj, pressed_bg, LV_STATE_USER_1);
    lv_obj_set_style_border_color(obj, pressed_border, LV_STATE_USER_1);
    lv_obj_set_style_border_width(obj, pressed_border_w, LV_STATE_USER_1);
}

// Card: dark surface, accent border on press. Currently unused — the
// home-screen cards use style_color_tile instead. Kept as a styling
// option for any future dim-card surface; matches the no-fade /
// no-pulse behaviour of the other interactive styles.
void ui_theme_style_card(lv_obj_t *card, lv_color_t accent)
{
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_grad_color(card, DARK_FOR_GRAD, 0);
    lv_obj_set_style_bg_grad_dir(card, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 28, 0);
    lv_obj_set_style_border_color(card, UI_COLOR_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_pad_all(card, 32, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);

    set_press_state(card, UI_COLOR_SURFACE_HI, accent, 3);
}

// Generic dim "off" tile (we don't really use it now but keep the API).
void ui_theme_style_tile(lv_obj_t *tile, lv_color_t accent, bool active)
{
    lv_obj_set_style_bg_color(tile, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(tile, 230, 0);
    lv_obj_set_style_radius(tile, 22, 0);
    lv_obj_set_style_border_color(tile, active ? accent : UI_COLOR_BORDER_DIM, 0);
    lv_obj_set_style_border_width(tile, active ? 2 : 1, 0);
    lv_obj_set_style_pad_all(tile, 18, 0);
    lv_obj_set_style_shadow_width(tile, 0, 0);
    lv_obj_set_style_transition(tile, press_trans(), 0);

    set_press_state(tile, UI_COLOR_SURFACE_HI, accent, 3);
    attach_pulse(tile);
}

// Strong colored tile: solid accent fill, white text/icons on top. Used
// for the home-screen Scenes / Devices cards. We use solid color (not a
// gradient) because LVGL's gradient cache can't hold many distinct
// gradients at once and falls back to a striped renderer.
//
// No fade transition / post-click pulse — the press triggers a screen
// load and the navigation is the feedback. Set_press_state still flips
// the border to a 4 px white ring instantly while a finger is down.
void ui_theme_style_color_tile(lv_obj_t *tile, lv_color_t accent)
{
    lv_obj_set_style_bg_color(tile, accent, 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(tile, 24, 0);
    lv_obj_set_style_border_width(tile, 0, 0);
    lv_obj_set_style_pad_all(tile, 18, 0);
    lv_obj_set_style_shadow_width(tile, 0, 0);

    set_press_state(tile, accent, lv_color_hex(0xFFFFFF), 4);
}

// Muted tile for inactive devices: flat dark surface, faint accent rim.
// On press, the rim brightens to full accent.
void ui_theme_style_muted_tile(lv_obj_t *tile, lv_color_t accent)
{
    lv_obj_set_style_bg_color(tile, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(tile, 24, 0);
    lv_obj_set_style_border_color(tile, UI_COLOR_BORDER_DIM, 0);
    lv_obj_set_style_border_width(tile, 1, 0);
    lv_obj_set_style_pad_all(tile, 18, 0);
    lv_obj_set_style_shadow_width(tile, 0, 0);
    lv_obj_set_style_transition(tile, press_trans(), 0);

    set_press_state(tile, UI_COLOR_SURFACE_HI, accent, 3);
    attach_pulse(tile);
}

// Static tile variants — no press transition, no click pulse. The owner is
// expected to convey state via re-styling (e.g. flipping bg colour on
// toggle), so we don't add any extra animation.
void ui_theme_style_color_tile_static(lv_obj_t *tile, lv_color_t accent)
{
    lv_obj_set_style_bg_color(tile, accent, 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(tile, 24, 0);
    lv_obj_set_style_border_width(tile, 0, 0);
    lv_obj_set_style_pad_all(tile, 18, 0);
    lv_obj_set_style_shadow_width(tile, 0, 0);
}

void ui_theme_style_muted_tile_static(lv_obj_t *tile, lv_color_t accent)
{
    (void)accent;
    lv_obj_set_style_bg_color(tile, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(tile, 24, 0);
    lv_obj_set_style_border_color(tile, UI_COLOR_BORDER_DIM, 0);
    lv_obj_set_style_border_width(tile, 1, 0);
    lv_obj_set_style_pad_all(tile, 18, 0);
    lv_obj_set_style_shadow_width(tile, 0, 0);
}

// Scene tile: solid accent fill, no press animation. On click, USER_1 is
// added → 4 px white border appears; a one-shot 500 ms timer removes it.
#define SCENE_GLOW_MS 500

static void scene_clear_glow_cb(lv_timer_t *t)
{
    lv_obj_t *obj = lv_timer_get_user_data(t);
    if (obj && lv_obj_is_valid(obj)) {
        lv_obj_remove_state(obj, LV_STATE_USER_1);
    }
}

static void on_scene_click_glow(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_current_target_obj(e);
    lv_obj_add_state(obj, LV_STATE_USER_1);
    lv_timer_t *t = lv_timer_create(scene_clear_glow_cb, SCENE_GLOW_MS, obj);
    lv_timer_set_repeat_count(t, 1);
}

void ui_theme_style_scene_tile(lv_obj_t *tile, lv_color_t accent)
{
    lv_obj_set_style_bg_color(tile, accent, 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(tile, 24, 0);
    lv_obj_set_style_border_width(tile, 0, 0);
    lv_obj_set_style_pad_all(tile, 18, 0);
    lv_obj_set_style_shadow_width(tile, 0, 0);

    lv_obj_set_style_border_color(tile, lv_color_hex(0xFFFFFF), LV_STATE_USER_1);
    lv_obj_set_style_border_width(tile, 4, LV_STATE_USER_1);

    lv_obj_add_event_cb(tile, on_scene_click_glow, LV_EVENT_CLICKED, NULL);
}

void ui_theme_style_title(lv_obj_t *label)
{
    lv_obj_set_style_text_color(label, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_32, 0);
}

void ui_theme_style_subtitle(lv_obj_t *label)
{
    lv_obj_set_style_text_color(label, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_20, 0);
}

// ---- Gradient sliders ---------------------------------------------------
//
// LVGL stores the bg_grad style as a pointer to lv_grad_dsc_t — the
// descriptor must outlive the styled object. Make them static const so
// they live for the lifetime of the program.

static const lv_grad_dsc_t s_grad_brightness = {
    .stops = {
        { .color = { .red = 0x00, .green = 0x00, .blue = 0x00 }, .opa = LV_OPA_COVER, .frac = 0   },
        { .color = { .red = 0xFF, .green = 0xFF, .blue = 0xFF }, .opa = LV_OPA_COVER, .frac = 255 },
    },
    .stops_count = 2,
    .dir         = LV_GRAD_DIR_HOR,
};

static const lv_grad_dsc_t s_grad_hue = {
    .stops = {
        { .color = { .red = 0xFF, .green = 0x00, .blue = 0x00 }, .opa = LV_OPA_COVER, .frac =   0 },
        { .color = { .red = 0xFF, .green = 0xFF, .blue = 0x00 }, .opa = LV_OPA_COVER, .frac =  42 },
        { .color = { .red = 0x00, .green = 0xFF, .blue = 0x00 }, .opa = LV_OPA_COVER, .frac =  85 },
        { .color = { .red = 0x00, .green = 0xFF, .blue = 0xFF }, .opa = LV_OPA_COVER, .frac = 128 },
        { .color = { .red = 0x00, .green = 0x00, .blue = 0xFF }, .opa = LV_OPA_COVER, .frac = 170 },
        { .color = { .red = 0xFF, .green = 0x00, .blue = 0xFF }, .opa = LV_OPA_COVER, .frac = 213 },
        { .color = { .red = 0xFF, .green = 0x00, .blue = 0x00 }, .opa = LV_OPA_COVER, .frac = 255 },
    },
    .stops_count = 7,
    .dir         = LV_GRAD_DIR_HOR,
};

static const lv_grad_dsc_t s_grad_saturation = {
    .stops = {
        // Mid-grey at 0 (desaturated) → app accent at full saturation.
        // Without the current hue context this is the most useful general
        // cue; a future enhancement can recolour the right stop based on
        // the device's current hue value.
        { .color = { .red = 0x80, .green = 0x80, .blue = 0x80 }, .opa = LV_OPA_COVER, .frac = 0   },
        { .color = { .red = 0x6F, .green = 0xA8, .blue = 0xFF }, .opa = LV_OPA_COVER, .frac = 255 },
    },
    .stops_count = 2,
    .dir         = LV_GRAD_DIR_HOR,
};

static const lv_grad_dsc_t s_grad_cct = {
    .stops = {
        // Warm (~2200 K incandescent) → cool (~6500 K daylight).
        { .color = { .red = 0xFF, .green = 0xAA, .blue = 0x66 }, .opa = LV_OPA_COVER, .frac = 0   },
        { .color = { .red = 0xCC, .green = 0xDD, .blue = 0xFF }, .opa = LV_OPA_COVER, .frac = 255 },
    },
    .stops_count = 2,
    .dir         = LV_GRAD_DIR_HOR,
};

void ui_theme_style_gradient_slider(lv_obj_t *slider, ui_slider_kind_t kind)
{
    const lv_grad_dsc_t *grad = NULL;
    switch (kind) {
    case UI_SLIDER_KIND_BRIGHTNESS: grad = &s_grad_brightness; break;
    case UI_SLIDER_KIND_HUE:        grad = &s_grad_hue;        break;
    case UI_SLIDER_KIND_SATURATION: grad = &s_grad_saturation; break;
    case UI_SLIDER_KIND_CCT:        grad = &s_grad_cct;        break;
    }
    if (!grad) return;

    // Track: gradient fills the full bar; pill shape via LV_RADIUS_CIRCLE.
    // 32 px tall reads clearly at arm's length and gives finger-sized
    // drag headroom.
    lv_obj_set_style_bg_color(slider, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_grad(slider, grad, LV_PART_MAIN);
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_border_width(slider, 0, LV_PART_MAIN);
    lv_obj_set_height(slider, 32);

    // Indicator: transparent. The knob position alone signals the value;
    // a "filled" overlay would obscure the colour we just rendered.
    lv_obj_set_style_bg_opa(slider, LV_OPA_TRANSP, LV_PART_INDICATOR);

    // Knob: solid white disc with a 1-pixel dark outline. pad_all=0 means
    // the knob diameter matches the track thickness exactly (32 px), so
    // it travels as a circle inscribed in the track rather than bulging
    // above and below.
    lv_obj_set_style_bg_color(slider, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_border_color(slider, lv_color_hex(0x202028), LV_PART_KNOB);
    lv_obj_set_style_border_width(slider, 1, LV_PART_KNOB);
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(slider, 0, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(slider, 0, LV_PART_KNOB);
}

lv_obj_t *ui_color_chip(lv_obj_t *parent, int hue, int sat)
{
    if (hue < 0) hue = 0;
    if (hue > 360) hue = 360;
    if (sat < 0) sat = 0;
    if (sat > 100) sat = 100;
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, 28, 28);
    lv_obj_set_style_radius(box, 8, 0);
    lv_obj_set_style_bg_color(box, lv_color_hsv_to_rgb((uint16_t)hue, (uint8_t)sat, 100), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_border_opa(box, LV_OPA_40, 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return box;
}

// Used for Back, Reload, Done, scene-detail Activate, settings
// segmented buttons. No fade transition / post-click pulse — the action
// is a navigation or a value commit that re-renders on its own; the tail
// just delayed the perceived response without adding information.
void ui_theme_style_back_btn(lv_obj_t *btn)
{
    lv_obj_set_style_bg_color(btn, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(btn, 220, 0);
    lv_obj_set_style_radius(btn, 18, 0);
    lv_obj_set_style_border_color(btn, UI_COLOR_BORDER_DIM, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_text_color(btn, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(btn, &lv_font_montserrat_24, 0);
    lv_obj_set_style_pad_hor(btn, 32, 0);
    lv_obj_set_style_pad_ver(btn, 18, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);

    set_press_state(btn, UI_COLOR_SURFACE_HI, UI_COLOR_ACCENT, 2);
}

lv_obj_t *ui_theme_make_back_btn(lv_obj_t *parent, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    ui_theme_style_back_btn(btn);
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    // Two children laid out as a flex row so the icon-font glyph (which
    // Montserrat doesn't have) and the "Back" word can each render in
    // their own font.
    lv_obj_set_layout(btn, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btn, 8, 0);

    lv_obj_t *icon = lv_label_create(btn);
    lv_label_set_text(icon, ICON_BACK);
    lv_obj_set_style_text_color(icon, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(icon, UI_ICON_FONT_M, 0);

    lv_obj_t *text = lv_label_create(btn);
    lv_label_set_text(text, "Back");
    lv_obj_set_style_text_color(text, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(text, &lv_font_montserrat_24, 0);

    return btn;
}
