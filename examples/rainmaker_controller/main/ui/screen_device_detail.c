#include "ui.h"
#include "screen_welcome.h"
#include "ui_nav.h"
#include "theme.h"
#include "icons.h"
#include "device_style.h"
#include "status_bar.h"
#include "rmaker_data.h"
#include "esp_log.h"
#include "bsp/m5stack_tab5.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LV_FONT_DECLARE(ui_font_name_32);

static const char *TAG = "ui_devdetail";

// Throttle window for INT sliders: at most one set_param every THROTTLE_MS
// while the user is dragging, plus a guaranteed final-value send queued
// when they're inside the window.
#define THROTTLE_MS 500

// Per-widget context kept on each LVGL widget via user_data; freed on
// LV_EVENT_DELETE so navigation doesn't leak.
typedef struct {
    char                 *node_id;
    char                 *device_name;
    char                 *param_name;
    rmaker_param_dtype_t  dtype;
    lv_obj_t             *widget;            // the slider / switch / readonly label
    lv_obj_t             *value_label;       // numeric readout next to slider
    lv_timer_t           *throttle;          // pending settle send (one-shot)
    uint32_t              last_sent_tick;
    int32_t               pending_int;
    const char           *unit_format;       // printf format for the readout,
                                             // e.g. "%ld K", "%ld%%", "%ld°".
                                             // NULL → bare integer.
} param_ctx_t;

/* Registry of active param_ctx_t for this screen. Live-update path
 * walks it on every notify; widget DELETE handlers remove themselves.
 * Capped to fit ~any sane device — sensors + light + thermostat
 * topologies stay well under this. */
#define MAX_PARAM_CTXS  32
static param_ctx_t *s_ctx_registry[MAX_PARAM_CTXS];
static size_t       s_ctx_registry_count = 0;

static lv_obj_t *s_screen      = NULL;
static lv_obj_t *s_list        = NULL;
static lv_obj_t *s_placeholder = NULL;
static char     *s_node_id     = NULL;
static char     *s_device_name = NULL;
static char     *s_device_type = NULL;   // for the auto-resolution heuristic

/* Style row + modal — same pattern as screen_scene_detail. The bottom
 * "Style" row hosts a compact swatch; the modal hosts the actual picker. */
static lv_obj_t *s_dev_style_swatch       = NULL;
static lv_obj_t *s_dev_swatch_icon_label  = NULL;
static lv_obj_t *s_dev_style_modal        = NULL;

static void paint_dev_swatch(void);

static void param_ctx_registry_remove(param_ctx_t *p)
{
    for (size_t i = 0; i < s_ctx_registry_count; i++) {
        if (s_ctx_registry[i] != p) continue;
        for (size_t j = i + 1; j < s_ctx_registry_count; j++) {
            s_ctx_registry[j - 1] = s_ctx_registry[j];
        }
        s_ctx_registry_count--;
        s_ctx_registry[s_ctx_registry_count] = NULL;
        return;
    }
}

static void param_ctx_free(param_ctx_t *p)
{
    if (!p) return;
    if (p->throttle) lv_timer_delete(p->throttle);
    param_ctx_registry_remove(p);
    free(p->node_id);
    free(p->device_name);
    free(p->param_name);
    free(p);
}

static void on_widget_deleted(lv_event_t *e)
{
    param_ctx_free((param_ctx_t *)lv_event_get_user_data(e));
}

static void send_int_now(param_ctx_t *p)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%ld", (long)p->pending_int);
    rmaker_data_set_param(p->node_id, p->device_name, p->param_name, buf);
    p->last_sent_tick = lv_tick_get();
    ESP_LOGI(TAG, "set %s.%s = %s", p->device_name, p->param_name, buf);
}

// Settle send — fires THROTTLE_MS after the most-recent send so the value
// the user lands on is always pushed even if it fell within the throttle
// window. lv_timer_set_repeat_count(t, 1) makes it auto-delete after the
// callback returns; we just clear our handle.
static void throttle_fire_int(lv_timer_t *t)
{
    param_ctx_t *p = lv_timer_get_user_data(t);
    if (!p) return;
    p->throttle = NULL;
    send_int_now(p);
}

static void format_int_value(char *buf, size_t len, int32_t v, const char *fmt)
{
    if (fmt) snprintf(buf, len, fmt, (long)v);
    else     snprintf(buf, len, "%ld", (long)v);
}

static void on_slider_changed(lv_event_t *e)
{
    param_ctx_t *p = (param_ctx_t *)lv_event_get_user_data(e);
    lv_obj_t   *slider = lv_event_get_current_target_obj(e);
    int32_t     v = lv_slider_get_value(slider);

    // Update the numeric readout immediately for snappy feel.
    if (p->value_label) {
        char buf[24];
        format_int_value(buf, sizeof(buf), v, p->unit_format);
        lv_label_set_text(p->value_label, buf);
    }
    p->pending_int = v;

    // Throttle: if the previous send was at least THROTTLE_MS ago, send
    // immediately. Otherwise schedule a one-shot timer for the remainder
    // — but only if there isn't already one pending. Subsequent moves
    // just keep updating p->pending_int; the pending timer will fire with
    // the latest value.
    uint32_t now   = lv_tick_get();
    uint32_t since = now - p->last_sent_tick;
    if (since >= THROTTLE_MS) {
        send_int_now(p);
        return;
    }
    if (!p->throttle) {
        uint32_t delay = THROTTLE_MS - since;
        p->throttle = lv_timer_create(throttle_fire_int, delay, p);
        lv_timer_set_repeat_count(p->throttle, 1);
    }
}

static void on_switch_changed(lv_event_t *e)
{
    param_ctx_t *p  = (param_ctx_t *)lv_event_get_user_data(e);
    lv_obj_t   *sw  = lv_event_get_current_target_obj(e);
    bool        on  = lv_obj_has_state(sw, LV_STATE_CHECKED);
    rmaker_data_set_param(p->node_id, p->device_name, p->param_name,
                          on ? "true" : "false");
    ESP_LOGI(TAG, "set %s.%s = %s", p->device_name, p->param_name,
             on ? "true" : "false");
}

static ui_screen_show_fn_t s_detail_back;
static lv_obj_t *s_spin;
static bool s_reloading;

static void hide_detail_spin(void)
{
    if (s_spin && lv_obj_is_valid(s_spin)) lv_obj_delete(s_spin);
    s_spin = NULL;
}

static void show_detail_spin(void)
{
    hide_detail_spin();
    s_spin = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_spin);
    lv_obj_set_size(s_spin, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_spin, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_spin, LV_OPA_50, 0);
    lv_obj_add_flag(s_spin, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_spin, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *spin = lv_spinner_create(s_spin);
    lv_obj_set_size(spin, 84, 84);
    lv_spinner_set_anim_params(spin, 900, 70);
    lv_obj_set_style_arc_width(spin, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_width(spin, 8, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0x2A3348), LV_PART_MAIN);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0x4FC3F7), LV_PART_INDICATOR);
    lv_obj_align(spin, LV_ALIGN_CENTER, 0, -16);

    lv_obj_t *lbl = lv_label_create(s_spin);
    lv_label_set_text(lbl, "Refreshing");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 48);
    lv_obj_move_foreground(s_spin);
}

static void render_from_cache(void);

void ui_device_detail_set_back(ui_screen_show_fn_t fn)
{
    s_detail_back = fn;
}

static void on_back_clicked(lv_event_t *e)
{
    (void)e;
    if (s_detail_back) s_detail_back();
    else               ui_show_devices();
}

static void on_reload_clicked(lv_event_t *e)
{
    (void)e;
    if (s_reloading) return;
    /* Reload is the user's "I think structure changed" action — trigger
     * a full node_details fetch instead of the lightweight params-only
     * refresh that runs in the background. The spinner stays up until
     * that fetch lands. */
    s_reloading = true;
    show_detail_spin();
    rmaker_data_request_full_refresh();
}

/* Style picker state — refs to the icon and colour buttons we built into
 * the Style section. Cleared on screen delete. */
static lv_obj_t *s_dev_icon_auto                                    = NULL;
static lv_obj_t *s_dev_icon_btns[DEVICE_ICON_PRESET_COUNT]          = { NULL };
static lv_obj_t *s_dev_color_auto                                   = NULL;
static lv_obj_t *s_dev_color_btns[DEVICE_COLOR_PRESET_COUNT]        = { NULL };

static void paint_dev_picker(void)
{
    if (!s_node_id || !s_device_name) return;
    device_style_t cur = device_style_get(s_node_id, s_device_name);

    for (int i = 0; i < DEVICE_ICON_PRESET_COUNT; i++) {
        if (!s_dev_icon_btns[i] || !lv_obj_is_valid(s_dev_icon_btns[i])) continue;
        bool active = (cur.icon_idx == (uint8_t)i);
        lv_obj_set_style_border_color(s_dev_icon_btns[i],
            active ? UI_COLOR_ACCENT : UI_COLOR_BORDER_DIM, 0);
        lv_obj_set_style_border_width(s_dev_icon_btns[i], active ? 2 : 1, 0);
    }
    if (s_dev_icon_auto && lv_obj_is_valid(s_dev_icon_auto)) {
        bool active = (cur.icon_idx == DEVICE_STYLE_AUTO);
        lv_obj_set_style_border_color(s_dev_icon_auto,
            active ? UI_COLOR_ACCENT : UI_COLOR_BORDER_DIM, 0);
        lv_obj_set_style_border_width(s_dev_icon_auto, active ? 2 : 1, 0);
    }

    for (int i = 0; i < DEVICE_COLOR_PRESET_COUNT; i++) {
        if (!s_dev_color_btns[i] || !lv_obj_is_valid(s_dev_color_btns[i])) continue;
        bool active = (cur.color_idx == (uint8_t)i);
        lv_obj_set_style_border_color(s_dev_color_btns[i],
            active ? UI_COLOR_TEXT : UI_COLOR_BORDER_DIM, 0);
        lv_obj_set_style_border_width(s_dev_color_btns[i], active ? 3 : 1, 0);
    }
    if (s_dev_color_auto && lv_obj_is_valid(s_dev_color_auto)) {
        bool active = (cur.color_idx == DEVICE_STYLE_AUTO);
        lv_obj_set_style_border_color(s_dev_color_auto,
            active ? UI_COLOR_ACCENT : UI_COLOR_BORDER_DIM, 0);
        lv_obj_set_style_border_width(s_dev_color_auto, active ? 2 : 1, 0);
    }

    paint_dev_swatch();
}

static void paint_dev_swatch(void)
{
    if (!s_dev_style_swatch || !lv_obj_is_valid(s_dev_style_swatch)) return;
    if (!s_node_id || !s_device_name) return;
    const char *icon  = NULL;
    uint32_t    color = 0;
    device_style_resolve(s_node_id, s_device_name,
                         s_device_type ? s_device_type : "",
                         &icon, &color);
    lv_obj_set_style_bg_color(s_dev_style_swatch, lv_color_hex(color), 0);
    if (s_dev_swatch_icon_label && lv_obj_is_valid(s_dev_swatch_icon_label) && icon) {
        lv_label_set_text(s_dev_swatch_icon_label, icon);
    }
}

static void on_dev_icon_clicked(lv_event_t *e)
{
    uint8_t idx = (uint8_t)(intptr_t)lv_event_get_user_data(e);
    device_style_t cur = device_style_get(s_node_id, s_device_name);
    cur.icon_idx = idx;
    device_style_set(s_node_id, s_device_name, cur);
    paint_dev_picker();
}

static void on_dev_color_clicked(lv_event_t *e)
{
    uint8_t idx = (uint8_t)(intptr_t)lv_event_get_user_data(e);
    device_style_t cur = device_style_get(s_node_id, s_device_name);
    cur.color_idx = idx;
    device_style_set(s_node_id, s_device_name, cur);
    paint_dev_picker();
}

static void on_screen_deleted(lv_event_t *e)
{
    (void)e;
    /* Drop the data-change subscription before LVGL tears down the
     * widget tree — otherwise a notify fired between the unsubscribe
     * and the param_ctx_free DELETE handlers could try to touch a
     * half-deleted slider. */
    rmaker_data_subscribe(NULL, NULL);
    s_reloading = false;
    hide_detail_spin();

    /* Drop a stray modal so it doesn't leak onto the next screen. */
    if (s_dev_style_modal && lv_obj_is_valid(s_dev_style_modal)) {
        lv_obj_delete_async(s_dev_style_modal);
    }
    s_dev_style_modal      = NULL;
    s_dev_style_swatch     = NULL;
    s_dev_swatch_icon_label = NULL;

    free(s_node_id);     s_node_id     = NULL;
    free(s_device_name); s_device_name = NULL;
    free(s_device_type); s_device_type = NULL;
    s_screen      = NULL;
    s_list        = NULL;
    s_placeholder = NULL;
    s_dev_icon_auto  = NULL;
    s_dev_color_auto = NULL;
    for (int i = 0; i < DEVICE_ICON_PRESET_COUNT; i++)  s_dev_icon_btns[i]  = NULL;
    for (int i = 0; i < DEVICE_COLOR_PRESET_COUNT; i++) s_dev_color_btns[i] = NULL;
    /* Each widget's LV_EVENT_DELETE handler will call
     * param_ctx_free which de-registers itself, so by the time LVGL
     * finishes tearing down the screen the registry will be empty.
     * Belt-and-braces reset here in case any leaked through. */
    for (size_t i = 0; i < MAX_PARAM_CTXS; i++) s_ctx_registry[i] = NULL;
    s_ctx_registry_count = 0;
}

// One row of the param list: [name | widget | value-readout].
static lv_obj_t *make_row(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 80);
    lv_obj_set_style_bg_color(row, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 16, 0);
    lv_obj_set_style_pad_hor(row, 24, 0);
    lv_obj_set_style_pad_ver(row, 12, 0);
    lv_obj_set_style_pad_column(row, 16, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
    return row;
}

static void add_name_label(lv_obj_t *row, const char *text)
{
    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, text);
    lv_obj_set_width(l, 280);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
}

static param_ctx_t *make_param_ctx(const rmaker_param_t *par)
{
    param_ctx_t *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->node_id     = strdup(s_node_id);
    p->device_name = strdup(s_device_name);
    p->param_name  = strdup(par->name);
    p->dtype       = par->dtype;
    if (s_ctx_registry_count < MAX_PARAM_CTXS) {
        s_ctx_registry[s_ctx_registry_count++] = p;
    }
    return p;
}

static void render_bool_row(lv_obj_t *parent, const rmaker_param_t *par)
{
    lv_obj_t *row = make_row(parent);
    add_name_label(row, par->name);

    // Spacer pushes the switch to the right.
    lv_obj_t *spacer = lv_obj_create(row);
    lv_obj_remove_style_all(spacer);
    lv_obj_set_height(spacer, 1);
    lv_obj_set_flex_grow(spacer, 1);

    param_ctx_t *p = make_param_ctx(par);
    lv_obj_t    *sw = lv_switch_create(row);
    lv_obj_set_size(sw, 80, 44);
    if (par->value.b) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, on_switch_changed, LV_EVENT_VALUE_CHANGED, p);
    lv_obj_add_event_cb(sw, on_widget_deleted, LV_EVENT_DELETE,        p);
    if (p) p->widget = sw;
}

static void render_int_slider_row(lv_obj_t *parent, const rmaker_param_t *par)
{
    lv_obj_t *row = make_row(parent);
    add_name_label(row, par->name);

    int32_t mn = par->i_min;
    int32_t mx = par->i_max;
    if (par->ui == RMAKER_UI_HUE_SLIDER) { mn = 0; mx = 360; }
    if (mx <= mn) { mx = mn + 100; }                     // safety

    int32_t cur = par->value.i;
    if (cur < mn) cur = mn;
    if (cur > mx) cur = mx;

    param_ctx_t *p = make_param_ctx(par);

    lv_obj_t *slider = lv_slider_create(row);
    lv_obj_set_height(slider, 32);
    lv_obj_set_flex_grow(slider, 1);
    lv_slider_set_range(slider, mn, mx);
    lv_slider_set_value(slider, cur, LV_ANIM_OFF);
    lv_obj_add_event_cb(slider, on_slider_changed,  LV_EVENT_VALUE_CHANGED, p);
    lv_obj_add_event_cb(slider, on_widget_deleted,  LV_EVENT_DELETE,        p);
    if (p) p->widget = slider;

    // Extend the click area to the full row height (row is 80 px, slider
    // sits centred inside). Gives the user a finger-sized drag target
    // even though the visual bar is only 32 px tall.
    lv_obj_set_ext_click_area(slider, 24);

    // Apply a gradient track + unit-formatted readout for known param
    // types. Falls back to a flat slider with bare integer label for
    // anything we don't recognise.
    if (par->type) {
        if (!strcmp(par->type, "esp.param.hue") ||
            par->ui == RMAKER_UI_HUE_SLIDER) {
            ui_theme_style_gradient_slider(slider, UI_SLIDER_KIND_HUE);
            p->unit_format = "%ld\xC2\xB0";          // "180°" (UTF-8 degree)
        } else if (!strcmp(par->type, "esp.param.brightness") ||
                   !strcmp(par->type, "esp.param.intensity")) {
            ui_theme_style_gradient_slider(slider, UI_SLIDER_KIND_BRIGHTNESS);
            p->unit_format = "%ld%%";
        } else if (!strcmp(par->type, "esp.param.saturation")) {
            ui_theme_style_gradient_slider(slider, UI_SLIDER_KIND_SATURATION);
            p->unit_format = "%ld%%";
        } else if (!strcmp(par->type, "esp.param.cct") ||
                   !strcmp(par->type, "esp.param.color-temperature")) {
            ui_theme_style_gradient_slider(slider, UI_SLIDER_KIND_CCT);
            // No unit suffix — Kelvin is implied by the param name.
        }
    }

    char buf[24];
    format_int_value(buf, sizeof(buf), cur, p->unit_format);
    lv_obj_t *vlbl = lv_label_create(row);
    lv_label_set_text(vlbl, buf);
    // 110 px fits "6500 K" comfortably; the bare "%" / "°" formats fit too.
    lv_obj_set_width(vlbl, 110);
    lv_obj_set_style_text_color(vlbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(vlbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_align(vlbl, LV_TEXT_ALIGN_RIGHT, 0);
    p->value_label = vlbl;
}

/* Format a readonly param value into a caller-supplied buffer. Shared
 * with the live-update path so both the initial render and subsequent
 * MQTT-driven refreshes use the same stringification rules. */
static void readonly_format(const rmaker_param_t *par, char *buf, size_t len)
{
    switch (par->dtype) {
    case RMAKER_PARAM_BOOL:
        snprintf(buf, len, "%s", par->value.b ? "true" : "false");
        break;
    case RMAKER_PARAM_INT:
        snprintf(buf, len, "%ld", (long)par->value.i);
        break;
    case RMAKER_PARAM_FLOAT:
        snprintf(buf, len, "%g", (double)par->value.f);
        break;
    case RMAKER_PARAM_STRING:
        snprintf(buf, len, "%s", par->value.s ? par->value.s : "");
        break;
    default:
        snprintf(buf, len, "-");
        break;
    }
}

static void render_readonly_row(lv_obj_t *parent, const rmaker_param_t *par)
{
    lv_obj_t *row = make_row(parent);
    add_name_label(row, par->name);

    char buf[64];
    readonly_format(par, buf, sizeof(buf));

    /* Track the value label so MQTT pushes can update it without a
     * full row rebuild. The param_ctx_t for read-only rows has no
     * widget input — its widget pointer stays NULL and value_label
     * is the only thing the live-update path touches. */
    param_ctx_t *p = make_param_ctx(par);

    lv_obj_t *vlbl = lv_label_create(row);
    lv_label_set_text(vlbl, buf);
    lv_obj_set_flex_grow(vlbl, 1);
    lv_label_set_long_mode(vlbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(vlbl, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(vlbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_align(vlbl, LV_TEXT_ALIGN_RIGHT, 0);
    /* Attach the registry-removal DELETE handler to the label so its
     * lifetime tracks the row. Sliders / switches reuse the same
     * handler attached to their own widget; here the value label is
     * the row's longest-lived child. */
    lv_obj_add_event_cb(vlbl, on_widget_deleted, LV_EVENT_DELETE, p);
    if (p) {
        p->widget      = NULL;
        p->value_label = vlbl;
    }
}

static void render_param(lv_obj_t *parent, const rmaker_param_t *par)
{
    if (par->writable && par->dtype == RMAKER_PARAM_BOOL) {
        render_bool_row(parent, par);
        return;
    }
    if (par->writable && par->dtype == RMAKER_PARAM_INT &&
        (par->ui == RMAKER_UI_SLIDER || par->ui == RMAKER_UI_HUE_SLIDER)) {
        render_int_slider_row(parent, par);
        return;
    }
    // Anything else (read-only, dropdowns, text inputs, triggers) →
    // simple value label for now.
    render_readonly_row(parent, par);
}

/* ---- Style picker rendering ----------------------------------------- */

static void style_btn_base_dev(lv_obj_t *btn, int size)
{
    lv_obj_set_size(btn, size, size);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_bg_color(btn, UI_COLOR_SURFACE_HI, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, UI_COLOR_BORDER_DIM, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
}

static lv_obj_t *make_picker_row_dev(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    /* Wrap onto subsequent rows when buttons overflow — horizontal
     * scrolling here is hard to discover. Height auto-fits the wrapped
     * content (especially relevant for the 17-button device row). */
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_set_style_pad_row(row, 10, 0);
    return row;
}

static void make_section_header_dev(lv_obj_t *parent, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_color(l, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
    lv_obj_set_style_pad_top(l, 12, 0);
    lv_obj_set_style_pad_bottom(l, 4, 0);
}

static void render_dev_style_picker(lv_obj_t *parent)
{
    make_section_header_dev(parent, "Style - Icon");
    lv_obj_t *icon_row = make_picker_row_dev(parent);

    s_dev_icon_auto = lv_button_create(icon_row);
    style_btn_base_dev(s_dev_icon_auto, 60);
    lv_obj_add_event_cb(s_dev_icon_auto, on_dev_icon_clicked,
                        LV_EVENT_CLICKED, (void *)(intptr_t)DEVICE_STYLE_AUTO);
    lv_obj_t *auto_lbl = lv_label_create(s_dev_icon_auto);
    lv_label_set_text(auto_lbl, "Auto");
    lv_obj_set_style_text_color(auto_lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(auto_lbl, &lv_font_montserrat_20, 0);
    lv_obj_center(auto_lbl);

    for (int i = 0; i < DEVICE_ICON_PRESET_COUNT; i++) {
        lv_obj_t *btn = lv_button_create(icon_row);
        style_btn_base_dev(btn, 60);
        lv_obj_add_event_cb(btn, on_dev_icon_clicked,
                            LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *lbl = lv_label_create(btn);
        lv_label_set_text(lbl, device_icon_presets[i]);
        lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(lbl, UI_ICON_FONT_M, 0);
        lv_obj_center(lbl);
        s_dev_icon_btns[i] = btn;
    }

    make_section_header_dev(parent, "Style - Colour");
    lv_obj_t *color_row = make_picker_row_dev(parent);

    s_dev_color_auto = lv_button_create(color_row);
    style_btn_base_dev(s_dev_color_auto, 56);
    lv_obj_add_event_cb(s_dev_color_auto, on_dev_color_clicked,
                        LV_EVENT_CLICKED, (void *)(intptr_t)DEVICE_STYLE_AUTO);
    lv_obj_t *cauto_lbl = lv_label_create(s_dev_color_auto);
    lv_label_set_text(cauto_lbl, "Auto");
    lv_obj_set_style_text_color(cauto_lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(cauto_lbl, &lv_font_montserrat_20, 0);
    lv_obj_center(cauto_lbl);

    for (int i = 0; i < DEVICE_COLOR_PRESET_COUNT; i++) {
        lv_obj_t *btn = lv_button_create(color_row);
        style_btn_base_dev(btn, 56);
        lv_obj_set_style_bg_color(btn, lv_color_hex(device_color_presets[i]), 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_add_event_cb(btn, on_dev_color_clicked,
                            LV_EVENT_CLICKED, (void *)(intptr_t)i);
        s_dev_color_btns[i] = btn;
    }

    paint_dev_picker();
}

/* ---- Style row + modal -------------------------------------------------- */

static void close_dev_style_modal(void)
{
    if (!s_dev_style_modal) return;
    lv_obj_delete_async(s_dev_style_modal);
    s_dev_style_modal = NULL;
    s_dev_icon_auto  = NULL;
    s_dev_color_auto = NULL;
    for (int i = 0; i < DEVICE_ICON_PRESET_COUNT; i++)  s_dev_icon_btns[i]  = NULL;
    for (int i = 0; i < DEVICE_COLOR_PRESET_COUNT; i++) s_dev_color_btns[i] = NULL;
}

static void on_dev_modal_overlay_clicked(lv_event_t *e)
{
    if (lv_event_get_target(e) == lv_event_get_current_target(e)) {
        close_dev_style_modal();
    }
}

static void on_dev_modal_done_clicked(lv_event_t *e)
{
    (void)e;
    close_dev_style_modal();
}

static void open_dev_style_modal(lv_event_t *e)
{
    (void)e;
    if (s_dev_style_modal) return;

    lv_obj_t *ov = lv_obj_create(lv_layer_top());
    s_dev_style_modal = ov;
    lv_obj_remove_style_all(ov);
    lv_obj_set_size(ov, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(ov, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_70, 0);
    lv_obj_remove_flag(ov, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ov, on_dev_modal_overlay_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = lv_obj_create(ov);
    /* Height auto-fits the wrapped picker rows. */
    lv_obj_set_size(card, 1100, LV_SIZE_CONTENT);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 24, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 24, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(card, 4, 0);

    lv_obj_t *hdr = lv_obj_create(card);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, LV_PCT(100), 56);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *htitle = lv_label_create(hdr);
    lv_label_set_text(htitle, "Style");
    lv_obj_set_style_text_color(htitle, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(htitle, &lv_font_montserrat_32, 0);
    lv_obj_set_flex_grow(htitle, 1);

    lv_obj_t *done = lv_button_create(hdr);
    ui_theme_style_back_btn(done);
    lv_obj_add_event_cb(done, on_dev_modal_done_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *done_lbl = lv_label_create(done);
    lv_label_set_text(done_lbl, "Done");
    lv_obj_center(done_lbl);

    render_dev_style_picker(card);
}

static void on_dev_style_row_clicked(lv_event_t *e)
{
    open_dev_style_modal(e);
}

static void render_dev_style_row(lv_obj_t *parent)
{
    make_section_header_dev(parent, "Appearance");

    lv_obj_t *row = make_row(parent);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, on_dev_style_row_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, "Style");
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
    lv_obj_set_flex_grow(l, 1);

    lv_obj_t *sw = lv_obj_create(row);
    lv_obj_remove_style_all(sw);
    lv_obj_set_size(sw, 48, 48);
    lv_obj_set_style_radius(sw, 12, 0);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(sw, 1, 0);
    lv_obj_set_style_border_color(sw, UI_COLOR_BORDER_DIM, 0);
    lv_obj_remove_flag(sw, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(sw, LV_OBJ_FLAG_CLICKABLE);
    s_dev_style_swatch = sw;

    lv_obj_t *gl = lv_label_create(sw);
    lv_obj_set_style_text_color(gl, lv_color_white(), 0);
    lv_obj_set_style_text_font(gl, UI_ICON_FONT_M, 0);
    lv_obj_center(gl);
    s_dev_swatch_icon_label = gl;

    paint_dev_swatch();
}

/* Apply latest cache values to existing widgets — driven by the
 * rmaker_data change notification. Skips widgets that are currently
 * being interacted with (pressed) or have a throttled local send
 * still in flight, so background MQTT pushes never clobber a user's
 * in-progress drag. */
static void apply_live_updates(void)
{
    if (!s_list || !lv_obj_is_valid(s_list)) return;
    if (s_ctx_registry_count == 0)             return;

    rmaker_data_lock();
    size_t                count = 0;
    const rmaker_node_t  *nodes = rmaker_data_nodes(&count);
    const rmaker_device_t *dev = NULL;
    for (size_t i = 0; i < count; i++) {
        if (!nodes[i].id || !s_node_id || strcmp(nodes[i].id, s_node_id) != 0) continue;
        for (size_t d = 0; d < nodes[i].devices_count; d++) {
            if (!nodes[i].devices[d].name || !s_device_name) continue;
            if (strcmp(nodes[i].devices[d].name, s_device_name) == 0) {
                dev = &nodes[i].devices[d];
                break;
            }
        }
        break;
    }
    if (!dev) { rmaker_data_unlock(); return; }

    /* Iterate the registry by index up to a snapshot count — a widget
     * delete during the walk would shift later entries but never
     * before the current index, so we're safe. */
    size_t snapshot = s_ctx_registry_count;
    for (size_t i = 0; i < snapshot && i < s_ctx_registry_count; i++) {
        param_ctx_t *p = s_ctx_registry[i];
        if (!p || !p->param_name) continue;

        const rmaker_param_t *par = NULL;
        for (size_t k = 0; k < dev->params_count; k++) {
            if (dev->params[k].name &&
                strcmp(dev->params[k].name, p->param_name) == 0) {
                par = &dev->params[k];
                break;
            }
        }
        if (!par) continue;

        if (p->widget && lv_obj_is_valid(p->widget)) {
            /* Don't fight an in-progress user gesture. LV_STATE_PRESSED
             * is set while the finger is on the widget; the throttle
             * timer indicates a local set_param send is in flight whose
             * confirmation will arrive shortly. */
            if (lv_obj_has_state(p->widget, LV_STATE_PRESSED)) continue;
            if (p->throttle)                                   continue;

            if (par->dtype == RMAKER_PARAM_INT &&
                lv_obj_check_type(p->widget, &lv_slider_class)) {
                int32_t v = par->value.i;
                if (v != lv_slider_get_value(p->widget)) {
                    lv_slider_set_value(p->widget, v, LV_ANIM_OFF);
                    if (p->value_label && lv_obj_is_valid(p->value_label)) {
                        char buf[24];
                        format_int_value(buf, sizeof(buf), v, p->unit_format);
                        lv_label_set_text(p->value_label, buf);
                    }
                }
            } else if (par->dtype == RMAKER_PARAM_BOOL &&
                       lv_obj_check_type(p->widget, &lv_switch_class)) {
                bool new_state = par->value.b;
                bool cur_state = lv_obj_has_state(p->widget, LV_STATE_CHECKED);
                if (new_state != cur_state) {
                    if (new_state) lv_obj_add_state(p->widget, LV_STATE_CHECKED);
                    else           lv_obj_remove_state(p->widget, LV_STATE_CHECKED);
                }
            }
        } else if (p->value_label && lv_obj_is_valid(p->value_label)) {
            /* Read-only label: just restamp from the cache. */
            char buf[64];
            readonly_format(par, buf, sizeof(buf));
            const char *cur = lv_label_get_text(p->value_label);
            if (!cur || strcmp(cur, buf) != 0) {
                lv_label_set_text(p->value_label, buf);
            }
        }
    }
    rmaker_data_unlock();
}

static void on_data_changed(void *user_data)
{
    (void)user_data;
    if (s_reloading) {
        rmaker_data_state_t st = rmaker_data_state();
        if (st == RMAKER_DATA_STATE_READY || st == RMAKER_DATA_STATE_ERROR) {
            s_reloading = false;
            hide_detail_spin();
            if (s_screen && lv_obj_is_valid(s_screen) && lv_screen_active() == s_screen) {
                render_from_cache();
            }
            return;
        }
    }
    if (ui_welcome_is_active()) return;
    if (!s_screen || !lv_obj_is_valid(s_screen)) return;
    if (lv_screen_active() != s_screen) return;
    apply_live_updates();
}

static void render_from_cache(void)
{
    if (!s_list || !lv_obj_is_valid(s_list)) return;
    lv_obj_clean(s_list);
    if (s_placeholder && lv_obj_is_valid(s_placeholder)) {
        lv_obj_delete(s_placeholder);
        s_placeholder = NULL;
    }

    rmaker_data_lock();
    size_t                 count = 0;
    const rmaker_node_t   *nodes = rmaker_data_nodes(&count);
    const rmaker_device_t *dev   = NULL;

    for (size_t i = 0; i < count; i++) {
        if (strcmp(nodes[i].id, s_node_id) != 0) continue;
        for (size_t d = 0; d < nodes[i].devices_count; d++) {
            if (strcmp(nodes[i].devices[d].name, s_device_name) == 0) {
                dev = &nodes[i].devices[d];
                break;
            }
        }
        break;
    }

    if (!dev) {
        s_placeholder = lv_label_create(s_screen);
        lv_label_set_text(s_placeholder, "Device no longer in cache");
        lv_obj_set_style_text_color(s_placeholder, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(s_placeholder, &lv_font_montserrat_24, 0);
        lv_obj_align(s_placeholder, LV_ALIGN_CENTER, 0, 30);
        rmaker_data_unlock();
        return;
    }

    /* Refresh the resolver input — cache may have re-typed since open. */
    free(s_device_type);
    s_device_type = dev->type ? strdup(dev->type) : NULL;

    // Order: primary param first (typically Power), then everything else
    // in cache order. Skip the runtime "Name" param — it's redundant with
    // the screen title.
    if (dev->primary_param) {
        for (size_t p = 0; p < dev->params_count; p++) {
            if (strcmp(dev->params[p].name, dev->primary_param) == 0) {
                render_param(s_list, &dev->params[p]);
                break;
            }
        }
    }
    for (size_t p = 0; p < dev->params_count; p++) {
        const rmaker_param_t *par = &dev->params[p];
        if (dev->primary_param && strcmp(par->name, dev->primary_param) == 0) continue;
        if (par->type && strcmp(par->type, "esp.param.name") == 0) continue;
        render_param(s_list, par);
    }
    rmaker_data_unlock();

    /* Customisation lives at the bottom — set-once and out of the way. */
    render_dev_style_row(s_list);
}

void ui_show_device_detail(const char *node_id, const char *device_name)
{
    if (!node_id || !device_name) return;

    bsp_display_lock(0);

    free(s_node_id);     s_node_id     = strdup(node_id);
    free(s_device_name); s_device_name = strdup(device_name);

    s_screen = lv_obj_create(NULL);
    ui_theme_apply_root(s_screen);
    ui_theme_add_accent_strip(s_screen, lv_color_hex(0x4FC3F7));
    lv_obj_add_event_cb(s_screen, on_screen_deleted, LV_EVENT_DELETE, NULL);

    ui_status_bar_create(s_screen,
                         s_detail_back == ui_show_control ? "Control  >  Device"
                                                          : "Devices  >  Detail");

    lv_obj_t *back = ui_theme_make_back_btn(s_screen, on_back_clicked);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 0, 80);

    lv_obj_t *reload = lv_button_create(s_screen);
    ui_theme_style_back_btn(reload);
    lv_obj_align(reload, LV_ALIGN_TOP_RIGHT, 0, 80);
    lv_obj_add_event_cb(reload, on_reload_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *reload_lbl = lv_label_create(reload);
    lv_label_set_text(reload_lbl, "Reload");
    lv_obj_center(reload_lbl);

    // Title shows the cache's display_name (runtime esp.param.name with
    // fallback to the static config name). Computed once at parse time.
    char title_text[64] = "Device";
    rmaker_data_lock();
    size_t              ncount = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&ncount);
    for (size_t i = 0; i < ncount; i++) {
        if (strcmp(nodes[i].id, node_id) != 0) continue;
        for (size_t d = 0; d < nodes[i].devices_count; d++) {
            const rmaker_device_t *dev = &nodes[i].devices[d];
            if (strcmp(dev->name, device_name) != 0) continue;
            const char *display = dev->display_name ? dev->display_name : dev->name;
            snprintf(title_text, sizeof(title_text), "%s", display);
            break;
        }
        break;
    }
    rmaker_data_unlock();

    bool title_cjk = false;
    for (const unsigned char *p = (const unsigned char *)title_text; *p; p++) {
        if (*p >= 0x80) {
            title_cjk = true;
            break;
        }
    }
    lv_obj_t *title = lv_label_create(s_screen);
    lv_label_set_text(title, title_text);
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, title_cjk ? &ui_font_name_32 : &lv_font_montserrat_24, 0);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(title, 640);
    lv_obj_align_to(title, back, LV_ALIGN_OUT_RIGHT_MID, 24, 0);

    s_list = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_size(s_list, LV_PCT(100), LV_PCT(70));
    lv_obj_align(s_list, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(s_list, 12, 0);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);

    render_from_cache();

    /* Subscribe to data-layer notifications so MQTT-driven param
     * pushes (Power toggled by another phone, brightness slider moved
     * elsewhere, sensor reading update) repaint our widgets without
     * the user having to back out and re-open the screen. */
    rmaker_data_subscribe(on_data_changed, NULL);

    ui_nav_load(s_screen);
    bsp_display_unlock();
}
