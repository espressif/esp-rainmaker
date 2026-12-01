#include "status_bar.h"
#include "battery.h"
#include "theme.h"
#include "icons.h"
#include "ui.h"
#include "prov_panel.h"
#include "rmaker_data.h"
#include "screenshot.h"
#include "esp_rmaker_core.h"
#include "esp_rmaker_standard_params.h"
#include "esp_rmaker_standard_types.h"
#include "esp_rmaker_utils.h"
#include "bsp/m5stack_tab5.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>

// Per-bar widget refs. The status bar is recreated on every screen, so
// we track the active instance in a single static slot — the prov_panel
// change callback uses it to find the wifi icon to repaint, and the
// rmaker controller-rename callback (via ui_refresh_controller_name) uses
// it to repaint the device-name label.
typedef struct {
    lv_obj_t *clock;
    lv_obj_t *wifi_icon;
    lv_obj_t *devname;
    lv_obj_t *bat_wrap;
    lv_obj_t *bat_fill;
    lv_obj_t *bat_pct;
    lv_obj_t *bat_bolt;
    lv_timer_t *timer;
    bool      welcome_title;   /* home bar: fixed "Welcome Home", not the node name */
    bool      force_node_name; /* devices bar: controller name, not the scope */
} bar_widgets_t;


static bar_widgets_t *s_active_bar = NULL;

/* Home, Devices and Settings keep their screens. Each has its own
 * status bar, so a Wi-Fi change has to repaint every live icon, not
 * only the bar created last. */
#define BAR_SLOTS 8
static bar_widgets_t *s_bars[BAR_SLOTS];

static void bar_track(bar_widgets_t *w)
{
    int free_i = -1;
    for (int i = 0; i < BAR_SLOTS; i++) {
        if (s_bars[i] == w) return;
        if (!s_bars[i] && free_i < 0) free_i = i;
    }
    if (free_i >= 0) s_bars[free_i] = w;
}

static void bar_untrack(bar_widgets_t *w)
{
    for (int i = 0; i < BAR_SLOTS; i++) {
        if (s_bars[i] == w) s_bars[i] = NULL;
    }
}

static void on_bar_deleted(lv_event_t *e)
{
    if (lv_event_get_target(e) != lv_event_get_current_target(e)) {
        return;
    }
    bar_widgets_t *w = lv_event_get_user_data(e);
    if (w->timer) {
        lv_timer_delete(w->timer);
    }
    bar_untrack(w);
    if (s_active_bar == w) {
        s_active_bar = NULL;
    }
    free(w);
}

// Read the controller's user-visible name from the local rmaker param.
// Phone-app rename → MQTT → param updated locally → readable here, no
// cloud round-trip. Returns NULL if the rmaker node isn't up yet.
static const char *get_controller_name(void)
{
    const esp_rmaker_node_t *node = esp_rmaker_get_node();
    if (!node) return NULL;
    esp_rmaker_device_t *dev = esp_rmaker_node_get_device_by_name(node, "RMController");
    if (!dev) return NULL;
    esp_rmaker_param_t *par = esp_rmaker_device_get_param_by_type(dev, ESP_RMAKER_PARAM_NAME);
    if (!par) return NULL;
    esp_rmaker_param_val_t *v = esp_rmaker_param_get_val(par);
    if (!v || v->type != RMAKER_VAL_TYPE_STRING) return NULL;
    return (v->val.s && v->val.s[0]) ? v->val.s : NULL;
}

/* Compose the centred status-bar banner. In ALL_DEVICES scope this is
 * the controller's own friendly name; in HOME/ROOM scope it's the
 * active home (and room) so the user can tell at a glance what the
 * tile grid is filtered to. Falls back gracefully when names haven't
 * been captured yet (e.g. on first boot before set_scope ran from the
 * picker). The result is written into the caller's buffer. */
static void compose_banner(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    buf[0] = '\0';
    rmaker_data_scope_t scope = rmaker_data_get_scope();
    if (scope == RMAKER_DATA_SCOPE_HOME) {
        const char *home = rmaker_data_get_scope_home_name();
        if (!home || !home[0]) home = rmaker_data_get_scope_home_id();
        if (home && home[0]) { snprintf(buf, len, "%s", home); return; }
    } else if (scope == RMAKER_DATA_SCOPE_ROOM) {
        const char *home = rmaker_data_get_scope_home_name();
        const char *room = rmaker_data_get_scope_room_name();
        if (!home || !home[0]) home = rmaker_data_get_scope_home_id();
        if (!room || !room[0]) room = rmaker_data_get_scope_room_id();
        /* ASCII '>' as the separator — Montserrat 24 doesn't ship the
         * Latin-1 middle dot (U+00B7) glyph, and dropping a font reload
         * just for this character isn't worth it. */
        if (home && room) { snprintf(buf, len, "%s > %s", home, room); return; }
        if (room) { snprintf(buf, len, "%s", room); return; }
    }
    /* ALL_DEVICES, or scope-name fallback. */
    const char *cname = get_controller_name();
    snprintf(buf, len, "%s", cname ? cname : "");
}

static const char *icon_for(ui_net_icon_t i)
{
    switch (i) {
    case UI_NET_ICON_OK:    return ICON_WIFI_OK;
    case UI_NET_ICON_ALERT: return ICON_WIFI_ALERT;
    case UI_NET_ICON_OFF:
    default:                return ICON_WIFI_OFF;
    }
}

static void paint_one_wifi(lv_obj_t *icon, const char *glyph)
{
    if (!icon || !lv_obj_is_valid(icon) || !glyph) return;
    const char *cur = lv_label_get_text(icon);
    /* lv_label_set_text invalidates the label every call — strcmp guard
     * avoids a redraw when the icon hasn't changed. */
    if (!cur || strcmp(cur, glyph) != 0) {
        lv_label_set_text(icon, glyph);
    }
}

static void refresh_wifi_icon(void)
{
    ui_net_status_t st;
    ui_prov_panel_get_status(&st);
    const char *icon = icon_for(st.icon);
    for (int i = 0; i < BAR_SLOTS; i++) {
        bar_widgets_t *w = s_bars[i];
        if (!w) continue;
        paint_one_wifi(w->wifi_icon, icon);
    }
}

void ui_status_bar_refresh_net(void)
{
    refresh_wifi_icon();
}

/* Inner width of the battery body. The fill grows with the percent. */
#define BAT_FILL_W 28

static void paint_battery(bar_widgets_t *w)
{
    if (!w || !w->bat_wrap || !lv_obj_is_valid(w->bat_wrap)) return;

    ui_battery_t b;
    if (!ui_battery_get(&b)) {
        lv_obj_add_flag(w->bat_wrap, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(w->bat_wrap, LV_OBJ_FLAG_HIDDEN);

    int pct = b.percent;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int fw = (BAT_FILL_W * pct) / 100;
    if (pct > 0 && fw < 3) fw = 3;
    lv_obj_set_width(w->bat_fill, fw);

    lv_color_t fill = (pct <= 15) ? lv_color_hex(0xFF6B6B)
                     : b.charging ? UI_COLOR_ON
                     : UI_COLOR_TEXT;
    lv_obj_set_style_bg_color(w->bat_fill, fill, 0);

    char buf[8];
    snprintf(buf, sizeof(buf), "%d%%", pct);
    const char *cur = lv_label_get_text(w->bat_pct);
    if (!cur || strcmp(cur, buf) != 0) lv_label_set_text(w->bat_pct, buf);
    lv_obj_set_style_text_color(w->bat_pct, b.charging ? UI_COLOR_ON : UI_COLOR_TEXT, 0);

    if (b.charging) lv_obj_remove_flag(w->bat_bolt, LV_OBJ_FLAG_HIDDEN);
    else            lv_obj_add_flag(w->bat_bolt, LV_OBJ_FLAG_HIDDEN);
}

/* Outline + level + percent. A bolt sits beside the percent while
 * current is flowing into the pack. Hidden until the first good sample. */
static void make_battery(lv_obj_t *parent, bar_widgets_t *w)
{
    lv_obj_t *wrap = lv_obj_create(parent);
    lv_obj_remove_style_all(wrap);
    lv_obj_set_size(wrap, LV_SIZE_CONTENT, 40);
    lv_obj_set_flex_flow(wrap, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wrap, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(wrap, 6, 0);
    lv_obj_remove_flag(wrap, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(wrap, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(wrap, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *body = lv_obj_create(wrap);
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, 36, 18);
    lv_obj_set_style_radius(body, 3, 0);
    lv_obj_set_style_border_width(body, 2, 0);
    lv_obj_set_style_border_color(body, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(body, 2, 0);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *fill = lv_obj_create(body);
    lv_obj_remove_style_all(fill);
    lv_obj_set_size(fill, 3, LV_PCT(100));
    lv_obj_set_style_radius(fill, 1, 0);
    lv_obj_set_style_bg_color(fill, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);
    lv_obj_align(fill, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_remove_flag(fill, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *nub = lv_obj_create(wrap);
    lv_obj_remove_style_all(nub);
    lv_obj_set_size(nub, 3, 8);
    lv_obj_set_style_radius(nub, 1, 0);
    lv_obj_set_style_bg_color(nub, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_opa(nub, LV_OPA_COVER, 0);
    lv_obj_set_style_margin_left(nub, -4, 0);
    lv_obj_remove_flag(nub, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *pct = lv_label_create(wrap);
    lv_label_set_text(pct, "--%");
    lv_obj_set_style_text_color(pct, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(pct, &lv_font_montserrat_20, 0);

    lv_obj_t *bolt = lv_label_create(wrap);
    lv_label_set_text(bolt, ICON_DEV_BOLT);
    lv_obj_set_style_text_color(bolt, lv_color_hex(0xFFB443), 0);
    lv_obj_set_style_text_font(bolt, UI_ICON_FONT_M, 0);
    lv_obj_add_flag(bolt, LV_OBJ_FLAG_HIDDEN);

    w->bat_wrap = wrap;
    w->bat_fill = fill;
    w->bat_pct  = pct;
    w->bat_bolt = bolt;
}

// 1 Hz tick for the clock and battery. Wi-Fi is updated via
// ui_prov_panel_subscribe → refresh_wifi_icon().
static void clock_tick(lv_timer_t *t)
{
    bar_widgets_t *w = lv_timer_get_user_data(t);
    if (!w) return;
    /* Persistent screens keep their status-bar timers. Updating a hidden
     * bar needlessly invalidates objects and competes with the visible
     * screen for draw time, so defer its refresh until it is active. */
    if (lv_obj_get_screen(w->clock) != lv_screen_active()) return;

    char buf[8];
    if (esp_rmaker_time_check()) {
        time_t now;
        struct tm tm_local;
        time(&now);
        localtime_r(&now, &tm_local);
        strftime(buf, sizeof(buf), "%H:%M", &tm_local);
    } else {
        snprintf(buf, sizeof(buf), "--:--");
    }
    const char *cur = lv_label_get_text(w->clock);
    if (!cur || strcmp(cur, buf) != 0) {
        lv_label_set_text(w->clock, buf);
    }
    paint_battery(w);
}

static void on_settings_clicked(lv_event_t *e)
{
    (void)e;
    ui_show_settings();
}

static void on_banner_clicked(lv_event_t *e)
{
    (void)e;
    /* Dev/docs trigger — single-tap the centred banner (home/room or
     * controller name) to dump the current screen to SD. The handler
     * is only attached when ui_screenshot_is_ready() returned true at
     * status-bar create time, so users without an SD card see a
     * non-interactive banner (no surprise toast). */
    ui_screenshot_capture();
}

static void on_banner_long_pressed(lv_event_t *e)
{
    (void)e;
    /* Delayed capture — gives the user time to open a modal or
     * navigate elsewhere before the snapshot lands. Solves the
     * lv_layer_top modal case where the overlay swallows the
     * banner-tap trigger. A live countdown toast shows the remaining
     * seconds; the toast is dismissed right before the capture so it
     * doesn't appear in the captured frame. */
    ui_screenshot_schedule(3000);
}

static void on_add_clicked(lv_event_t *e)
{
    (void)e;
    ui_show_add_device();
}

/* U+E145 is not in the Material Symbols subset, so a font glyph renders
 * blank. Draw the plus from two bars instead. */
static lv_obj_t *make_plus_btn(lv_obj_t *parent, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 44, 44);
    lv_obj_set_style_radius(btn, 22, 0);
    lv_obj_set_style_bg_color(btn, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x9CC4FF), LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *h = lv_obj_create(btn);
    lv_obj_remove_style_all(h);
    lv_obj_set_size(h, 18, 3);
    lv_obj_set_style_bg_color(h, lv_color_hex(0x0B0E14), 0);
    lv_obj_set_style_bg_opa(h, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(h, 1, 0);
    lv_obj_center(h);
    lv_obj_remove_flag(h, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *v = lv_obj_create(btn);
    lv_obj_remove_style_all(v);
    lv_obj_set_size(v, 3, 18);
    lv_obj_set_style_bg_color(v, lv_color_hex(0x0B0E14), 0);
    lv_obj_set_style_bg_opa(v, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(v, 1, 0);
    lv_obj_center(v);
    lv_obj_remove_flag(v, LV_OBJ_FLAG_CLICKABLE);
    return btn;
}

static lv_obj_t *make_round_icon_btn(lv_obj_t *parent, const char *icon,
                                     lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 40, 40);
    lv_obj_set_style_radius(btn, 20, 0);
    lv_obj_set_style_bg_color(btn, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(btn, 220, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, UI_COLOR_BORDER_DIM, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, UI_COLOR_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, UI_COLOR_ACCENT, LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, icon);
    lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(lbl, UI_ICON_FONT_M, 0);
    lv_obj_center(lbl);
    return btn;
}

static void banner_text(char *buf, size_t len, bool welcome_title, bool force_node_name)
{
    if (!buf || len == 0) return;
    if (welcome_title) {
        snprintf(buf, len, "Welcome Home");
        return;
    }
    if (force_node_name) {
        const char *cname = get_controller_name();
        snprintf(buf, len, "%s", (cname && cname[0]) ? cname : "ESP-RM-Controller");
        return;
    }
    compose_banner(buf, len);
}

static lv_obj_t *status_bar_create(lv_obj_t *parent, const char *location, bool show_add,
                                   bool welcome_title, bool force_node_name)
{
    const int bar_h = 56;
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, LV_PCT(100), bar_h);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *loc = lv_label_create(bar);
    lv_label_set_text(loc, location);
    lv_obj_set_style_text_color(loc, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(loc, &lv_font_montserrat_20, 0);
    lv_obj_align(loc, LV_ALIGN_LEFT_MID, 0, 0);

    // Centred banner. Shows the active scope (home / home·room) when
    // the user has narrowed the view via Settings; otherwise falls back
    // to the controller's own friendly name (helps tell multiple
    // controllers apart). Updated live by ui_refresh_controller_name
    // on either a rename or a scope change.
    char banner[80];
    banner_text(banner, sizeof(banner), welcome_title, force_node_name);
    lv_obj_t *devname = lv_label_create(bar);
    lv_label_set_text(devname, banner);
    lv_obj_set_style_text_color(devname, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(devname, &lv_font_montserrat_24, 0);
    lv_label_set_long_mode(devname, LV_LABEL_LONG_CLIP);
    lv_obj_set_size(devname, 300, 32);
    lv_obj_set_style_text_align(devname, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(devname, LV_ALIGN_CENTER, 0, 0);

    /* Screenshot trigger — single-tap the centred banner to dump the
     * current screen to SD. Only attached when an SD card is mounted
     * so users without one see a normal non-interactive label rather
     * than a tap target that fires an error toast. The banner has no
     * other interaction; clicks are unambiguous. */
    if (ui_screenshot_is_ready()) {
        lv_obj_add_flag(devname, LV_OBJ_FLAG_CLICKABLE);
        /* SHORT_CLICKED (not CLICKED) for the immediate trigger —
         * LV_EVENT_CLICKED also fires after a long-press release in
         * LVGL 9, which would double-fire a capture: the long-press
         * starts the 3 s schedule, and CLICKED on release immediately
         * fires a second one. SHORT_CLICKED only fires when no
         * long-press was registered, mirroring the same convention
         * used by the scene tile click vs long-press handlers. */
        lv_obj_add_event_cb(devname, on_banner_clicked,
                            LV_EVENT_SHORT_CLICKED, NULL);
        lv_obj_add_event_cb(devname, on_banner_long_pressed,
                            LV_EVENT_LONG_PRESSED, NULL);
    }

    // Right cluster: battery · wifi · settings · clock. Detail status
    // text (SSID, IP, cloud) lives in Settings → Network.
    lv_obj_t *right = lv_obj_create(bar);
    lv_obj_remove_style_all(right);
    lv_obj_set_size(right, show_add ? 500 : 420, bar_h);
    lv_obj_align(right, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(right, 14, 0);
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(right, LV_OBJ_FLAG_CLICKABLE);

    bar_widgets_t *w = calloc(1, sizeof(*w));
    if (w) make_battery(right, w);

    // Wi-Fi tri-state icon. Repainted from refresh_wifi_icon(), which is
    // wired to ui_prov_panel_subscribe below — no polling.
    lv_obj_t *wifi_icon = lv_label_create(right);
    lv_label_set_text(wifi_icon, ICON_WIFI_OFF);
    lv_obj_set_style_text_color(wifi_icon, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(wifi_icon, UI_ICON_FONT_M, 0);

    make_round_icon_btn(right, ICON_SETTINGS, on_settings_clicked);

    lv_obj_t *clock = lv_label_create(right);
    lv_label_set_text(clock, "--:--");
    lv_obj_set_style_text_color(clock, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(clock, &lv_font_montserrat_24, 0);
    /* Home puts a plus at the right edge. Size the clock to its text so
     * the digits sit next to Wi-Fi and Settings, and leave a wider gap
     * before the plus. Other screens keep the clock flush right. */
    if (show_add) {
        lv_obj_set_width(clock, LV_SIZE_CONTENT);
        lv_obj_set_style_text_align(clock, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_t *plus = make_plus_btn(right, on_add_clicked);
        lv_obj_set_style_margin_left(plus, 36, 0);
    } else {
        lv_obj_set_width(clock, 80);
        lv_obj_set_style_text_align(clock, LV_TEXT_ALIGN_RIGHT, 0);
    }

    if (w && lv_obj_add_event_cb(bar, on_bar_deleted, LV_EVENT_DELETE, w)) {
        w->clock           = clock;
        w->wifi_icon       = wifi_icon;
        w->devname         = devname;
        w->welcome_title   = welcome_title;
        w->force_node_name = force_node_name;
        bar_track(w);
        s_active_bar = w;

        ui_battery_start();
        w->timer = lv_timer_create(clock_tick, 1000, w);
        if (w->timer) {
            lv_timer_ready(w->timer);
        }

        ui_prov_panel_subscribe(refresh_wifi_icon);
        // Initial paint from the current cached state, no need to wait
        // for the next event.
        refresh_wifi_icon();
    } else {
        free(w);
    }

    return bar;
}

lv_obj_t *ui_status_bar_create(lv_obj_t *parent, const char *location)
{
    return status_bar_create(parent, location, false, false, false);
}

lv_obj_t *ui_status_bar_create_ex(lv_obj_t *parent, const char *location, bool show_add)
{
    /* Home is the only caller of the add button, and the only place the
     * centred node name ("ESP-RM-Controller") is replaced by "Welcome Home". */
    return status_bar_create(parent, location, show_add, show_add, false);
}

lv_obj_t *ui_status_bar_create_node(lv_obj_t *parent, const char *location)
{
    return status_bar_create(parent, location, false, false, true);
}

void ui_refresh_controller_name(void)
{
    if (!s_active_bar) return;
    if (!s_active_bar->devname || !lv_obj_is_valid(s_active_bar->devname)) return;
    if (s_active_bar->welcome_title) return;
    char want[80];
    banner_text(want, sizeof(want), false, s_active_bar->force_node_name);
    const char *cur = lv_label_get_text(s_active_bar->devname);
    if (!cur || strcmp(cur, want) != 0) {
        lv_label_set_text(s_active_bar->devname, want);
    }
}
