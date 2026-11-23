#include "ui.h"
#include "ui_nav.h"
#include "theme.h"
#include "icons.h"
#include "status_bar.h"
#include "group_params.h"
#include "scene_style.h"
#include "rmaker_data.h"
#include "ui_prefetch.h"
#include "esp_log.h"
#include "nvs.h"
#include "bsp/m5stack_tab5.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LV_FONT_DECLARE(ui_font_name_32);

#define SCENE_CARD_W 294
#define SCENE_CARD_H 168
#define SCENE_DELETE_W 132
#define SCENE_ACCENT 0xFFB443

static const char *TAG = "ui_scenes";

static const char *s_icons[] = {
    ICON_SCENE_AWAY,
    ICON_HOME,
    ICON_SCENE_READING,
    ICON_SCENE_MORNING,
    ICON_SCENE_EVENING,
};

#define USER_SCENE_MAX 8
#define USER_SCENE_LEN 32

typedef struct {
    char name[USER_SCENE_LEN];
    bool power;
    int  brightness_pct;
    bool color;            /* false: CCT, true: hue + saturation */
    int  cct_kelvin;
    int  hue;
    int  saturation_pct;
    int  icon;             /* index into scene_icon_presets */
} user_scene_t;

#define SCENE_ROOM_MAX 24

typedef struct {
    char key[64];
    char name[48];
    char **ids;
    size_t ids_n;
} scene_room_t;

static lv_obj_t *s_screen;
static lv_obj_t *s_status;
static lv_obj_t *s_grid;
static lv_obj_t *s_room_row;
static scene_room_t s_scene_rooms[SCENE_ROOM_MAX];
static size_t s_scene_room_n;
static int s_scene_room_sel;
static rmaker_home_t *s_scene_homes;
static size_t s_scene_homes_n;
static lv_obj_t *s_dim;
static lv_obj_t *s_modal;
static lv_obj_t *s_alert;
static lv_obj_t *s_name_input;
static lv_obj_t *s_kb;
static lv_obj_t *s_bri_box;
static lv_obj_t *s_mode_row;
static lv_obj_t *s_bri_lbl;
static lv_obj_t *s_cct_lbl;
static lv_obj_t *s_hue_lbl;
static lv_obj_t *s_sat_lbl;
static lv_obj_t *s_cct_box;
static lv_obj_t *s_hue_box;
static lv_obj_t *s_sat_box;
static lv_obj_t *s_tab_cct;
static lv_obj_t *s_tab_color;

static bool s_draft_power;
static int  s_draft_bri;
static bool s_draft_color;
static int  s_draft_cct;
static int  s_draft_hue;
static int  s_draft_sat;
static int  s_draft_icon;
static lv_obj_t *s_icon_btns[SCENE_ICON_PRESET_COUNT];

static user_scene_t s_user_scenes[USER_SCENE_MAX];
static size_t s_user_count;

static void fill_grid(void);
static void hide_keyboard(void);
static void hide_scene_busy(void);
static lv_timer_t *s_save_timer;
static void show_draft_color(bool color);
static void paint_room_status(void);

static void set_status(const char *text)
{
    if (s_status && lv_obj_is_valid(s_status)) lv_label_set_text(s_status, text);
}

static int preset_index(const char *glyph)
{
    for (int i = 0; i < SCENE_ICON_PRESET_COUNT; i++) {
        if (glyph && scene_icon_presets[i] && strcmp(scene_icon_presets[i], glyph) == 0) return i;
    }
    return 0;
}

static void scene_defaults(user_scene_t *sc)
{
    sc->power = true;
    sc->brightness_pct = 50;
    sc->color = false;
    sc->cct_kelvin = 2700;
    sc->hue = 30;
    sc->saturation_pct = 80;
    sc->icon = preset_index(ICON_SCENE_AWAY);
}

static void clamp_scene(user_scene_t *sc)
{
    if (sc->brightness_pct < 0) sc->brightness_pct = 0;
    if (sc->brightness_pct > 100) sc->brightness_pct = 100;
    if (sc->cct_kelvin < 2200) sc->cct_kelvin = 2200;
    if (sc->cct_kelvin > 6500) sc->cct_kelvin = 6500;
    if (sc->hue < 0) sc->hue = 0;
    if (sc->hue > 360) sc->hue = 360;
    if (sc->saturation_pct < 0) sc->saturation_pct = 0;
    if (sc->saturation_pct > 100) sc->saturation_pct = 100;
    if (sc->icon < 0 || sc->icon >= SCENE_ICON_PRESET_COUNT) sc->icon = preset_index(ICON_SCENE_AWAY);
}

static bool name_eq(const char *a, const char *b)
{
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == *b;
}

static void copy_scene_name(char *dst, size_t dst_n, const char *src)
{
    if (!dst || dst_n == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src == ' ') src++;
    size_t n = 0;
    for (; *src && n + 1 < dst_n; src++) {
        if (*src == '\n' || *src == '\r' || *src == '\t') continue;
        dst[n++] = *src;
    }
    while (n && dst[n - 1] == ' ') n--;
    dst[n] = '\0';
}

static bool scene_name_taken(const char *name)
{
    for (size_t i = 0; i < s_user_count; i++) {
        if (name_eq(s_user_scenes[i].name, name)) return true;
    }
    size_t count = 0;
    const group_preset_t *presets = group_presets(&count);
    for (size_t i = 0; i < count; i++) {
        if (presets[i].name && name_eq(presets[i].name, name)) return true;
    }
    return false;
}

static void scene_summary(const user_scene_t *sc, char *buf, size_t n)
{
    if (!sc->power) {
        snprintf(buf, n, "Off");
        return;
    }
    if (sc->color) {
        snprintf(buf, n, "On, %d%%", sc->brightness_pct);
    } else {
        snprintf(buf, n, "On, %d%%, %dK", sc->brightness_pct, sc->cct_kelvin);
    }
}

static void close_alert(void)
{
    if (s_alert) {
        lv_obj_delete(s_alert);
        s_alert = NULL;
    }
}

static void on_alert_ok(lv_event_t *e)
{
    (void)e;
    close_alert();
}

static void show_notice(const char *title, const char *message)
{
    if (s_alert) return;
    hide_keyboard();
    s_alert = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_alert, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_alert, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_alert, LV_OPA_50, 0);
    lv_obj_set_style_border_width(s_alert, 0, 0);
    lv_obj_set_style_radius(s_alert, 0, 0);
    lv_obj_set_style_pad_all(s_alert, 0, 0);
    lv_obj_remove_flag(s_alert, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = lv_obj_create(s_alert);
    lv_obj_set_size(card, 560, 260);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 28, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = lv_label_create(card);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(t, UI_COLOR_TEXT, 0);
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t *m = lv_label_create(card);
    lv_label_set_text(m, message);
    lv_obj_set_width(m, 500);
    lv_label_set_long_mode(m, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(m, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(m, UI_COLOR_TEXT_DIM, 0);
    lv_obj_align(m, LV_ALIGN_TOP_LEFT, 0, 52);

    lv_obj_t *ok = lv_button_create(card);
    lv_obj_set_size(ok, 140, 48);
    lv_obj_align(ok, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(ok, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_shadow_width(ok, 0, 0);
    lv_obj_add_event_cb(ok, on_alert_ok, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ol = lv_label_create(ok);
    lv_label_set_text(ol, "OK");
    lv_obj_set_style_text_font(ol, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(ol, lv_color_hex(0x0B0E14), 0);
    lv_obj_center(ol);
}

static void hide_keyboard(void)
{
    if (s_kb) {
        lv_obj_delete(s_kb);
        s_kb = NULL;
    }
}

static void close_scene_modal(void)
{
    if (s_save_timer) {
        lv_timer_delete(s_save_timer);
        s_save_timer = NULL;
    }
    hide_scene_busy();
    close_alert();
    hide_keyboard();
    if (s_modal) {
        lv_obj_delete(s_modal);
        s_modal = NULL;
    }
    if (s_dim) {
        lv_obj_delete(s_dim);
        s_dim = NULL;
    }
    s_name_input = NULL;
    s_bri_box = NULL;
    s_mode_row = NULL;
    s_bri_lbl = NULL;
    s_cct_lbl = NULL;
    s_hue_lbl = NULL;
    s_sat_lbl = NULL;
    s_cct_box = NULL;
    s_hue_box = NULL;
    s_sat_box = NULL;
    s_tab_cct = NULL;
    s_tab_color = NULL;
    for (int i = 0; i < SCENE_ICON_PRESET_COUNT; i++) s_icon_btns[i] = NULL;
}

static bool s_reloading;
static void show_scene_busy(const char *text);
static void hide_scene_busy(void);

static void on_screen_deleted(lv_event_t *e)
{
    (void)e;
    close_scene_modal();
    rmaker_data_subscribe(NULL, NULL);
    if (s_scene_homes) rmaker_home_array_free(s_scene_homes, s_scene_homes_n);
    s_scene_homes = NULL;
    s_scene_homes_n = 0;
    s_scene_room_n = 0;
    s_screen = NULL;
    s_status = NULL;
    s_grid = NULL;
    s_room_row = NULL;
    s_reloading = false;
    hide_scene_busy();
}

static void on_back_clicked(lv_event_t *e)
{
    (void)e;
    ui_show_home();
}

static void on_reload_clicked(lv_event_t *e)
{
    (void)e;
    if (s_reloading) return;
    s_reloading = true;
    show_scene_busy("Refreshing");
    rmaker_data_request_full_refresh();
}

static void on_data_changed(void *user_data)
{
    (void)user_data;
    if (s_reloading) {
        rmaker_data_state_t st = rmaker_data_state();
        if (st != RMAKER_DATA_STATE_READY && st != RMAKER_DATA_STATE_ERROR) return;
        s_reloading = false;
        group_scenes_seed_if_needed();
        fill_grid();
        hide_scene_busy();
        return;
    }
    group_scenes_seed_if_needed();
}

static void mark_scene_icon(lv_obj_t *card, lv_obj_t *glyph, bool active)
{
    lv_obj_set_style_bg_color(card, active ? lv_color_hex(0x3A2E22) : UI_COLOR_SURFACE, 0);
    lv_obj_set_style_border_width(card, active ? 3 : 1, 0);
    if (!glyph) return;
    if (active) {
        lv_obj_t *dot = lv_obj_create(card);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 40, 40);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(SCENE_ACCENT), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_align(dot, LV_ALIGN_TOP_LEFT, -4, -4);
        lv_obj_move_background(dot);
        lv_obj_set_style_text_color(glyph, lv_color_hex(0x1A1206), 0);
    } else {
        lv_obj_set_style_text_color(glyph, lv_color_hex(SCENE_ACCENT), 0);
    }
}

static bool run_scene(int kind, int index, const group_light_cmd_t *cmd, const char *name)
{
    bool on = group_scene_engage(kind, index, cmd);
    fill_grid();
    paint_room_status();
    ESP_LOGI(TAG, "scene %s %s", name ? name : "", on ? "on" : "off");
    return on;
}

static void on_preset_clicked(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    size_t count = 0;
    const group_preset_t *presets = group_presets(&count);
    if (idx < 0 || (size_t)idx >= count) return;
    const group_preset_t *preset = &presets[idx];
    group_light_cmd_t cmd = {
        .set_power = true,
        .power = preset->power,
        .set_brightness = preset->set_level,
        .brightness_pct = preset->brightness_pct,
        .set_cct = preset->set_level,
        .cct_kelvin = preset->cct_kelvin,
    };
    run_scene(1, idx, &cmd, preset->id);
}

static lv_obj_t *make_preset_card(lv_obj_t *parent, const group_preset_t *preset,
                                   const char *icon, int index)
{
    bool active = group_scene_is(1, index);
    lv_obj_t *card = lv_button_create(parent);
    lv_obj_set_size(card, SCENE_CARD_W, SCENE_CARD_H);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(SCENE_ACCENT), 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_add_event_cb(card, on_preset_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)index);

    lv_obj_t *glyph = lv_label_create(card);
    lv_label_set_text(glyph, icon ? icon : ICON_HOME);
    lv_obj_set_style_text_font(glyph, UI_ICON_FONT_M, 0);
    lv_obj_align(glyph, LV_ALIGN_TOP_LEFT, 0, 0);
    mark_scene_icon(card, glyph, active);

    lv_obj_t *name = lv_label_create(card);
    lv_label_set_text(name, preset->name);
    lv_obj_set_width(name, SCENE_CARD_W - 36);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(name, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(name, UI_COLOR_TEXT, 0);
    lv_obj_align(name, LV_ALIGN_TOP_LEFT, 0, 40);

    lv_obj_t *info = lv_label_create(card);
    lv_label_set_text(info, preset->info);
    lv_obj_set_width(info, SCENE_CARD_W - 44);
    lv_label_set_long_mode(info, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(info, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(info, UI_COLOR_TEXT_DIM, 0);
    lv_obj_align(info, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    return card;
}

static bool text_has_cjk(const char *s)
{
    if (!s) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p >= 0x80) return true;
    }
    return false;
}

static void load_user_scenes(void)
{
    s_user_count = 0;
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READONLY, &h) != ESP_OK) return;
    char buf[USER_SCENE_MAX * 96];
    size_t len = sizeof(buf);
    if (nvs_get_str(h, "usr_scn", buf, &len) == ESP_OK) {
        char *p = buf;
        while (*p && s_user_count < USER_SCENE_MAX) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            user_scene_t *sc = &s_user_scenes[s_user_count];
            memset(sc, 0, sizeof(*sc));
            scene_defaults(sc);
            char *tab = strchr(p, '\t');
            if (tab) *tab = '\0';
            copy_scene_name(sc->name, sizeof(sc->name), p);
            if (sc->name[0]) {
                if (tab) {
                    int power = 1, bri = 50, color = 0, cct = 2700, hue = 30, sat = 80, icon = -1;
                    int nfield = sscanf(tab + 1, "%d\t%d\t%d\t%d\t%d\t%d\t%d",
                                        &power, &bri, &color, &cct, &hue, &sat, &icon);
                    if (nfield >= 4) {
                        sc->power = power != 0;
                        sc->brightness_pct = bri;
                        sc->color = color != 0;
                        sc->cct_kelvin = cct;
                        sc->hue = hue;
                        sc->saturation_pct = sat;
                        if (nfield >= 7 && icon >= 0 && icon < SCENE_ICON_PRESET_COUNT) {
                            sc->icon = icon;
                        } else {
                            const char *glyph = NULL;
                            uint32_t color = 0;
                            scene_style_heuristic(sc->name, &glyph, &color);
                            sc->icon = preset_index(glyph);
                        }
                        clamp_scene(sc);
                    }
                }
                s_user_count++;
            }
            if (!nl) break;
            p = nl + 1;
        }
    }
    nvs_close(h);
}

size_t ui_user_scene_count(void)
{
    load_user_scenes();
    return s_user_count;
}

bool ui_user_scene_get(size_t index, ui_user_scene_info_t *out)
{
    if (!out || index >= s_user_count) return false;
    const user_scene_t *sc = &s_user_scenes[index];
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%s", sc->name);
    out->power = sc->power;
    out->brightness_pct = sc->brightness_pct;
    out->color = sc->color;
    out->cct_kelvin = sc->cct_kelvin;
    out->hue = sc->hue;
    out->saturation_pct = sc->saturation_pct;
    if (sc->icon >= 0 && sc->icon < SCENE_ICON_PRESET_COUNT) {
        out->icon = scene_icon_presets[sc->icon];
    }
    return true;
}

static bool save_user_scenes(void)
{
    char buf[USER_SCENE_MAX * 96];
    size_t used = 0;
    buf[0] = '\0';
    for (size_t i = 0; i < s_user_count; i++) {
        char line[96];
        const user_scene_t *sc = &s_user_scenes[i];
        int n = snprintf(line, sizeof(line), "%s%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d",
                         i ? "\n" : "", sc->name,
                         sc->power ? 1 : 0, sc->brightness_pct, sc->color ? 1 : 0,
                         sc->cct_kelvin, sc->hue, sc->saturation_pct, sc->icon);
        if (n < 0 || (size_t)n >= sizeof(line)) return false;
        if (used + (size_t)n >= sizeof(buf)) return false;
        memcpy(buf + used, line, (size_t)n + 1);
        used += (size_t)n;
    }
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_str(h, "usr_scn", buf);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

static void on_saved_clicked(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    if (idx >= s_user_count) return;
    const user_scene_t *sc = &s_user_scenes[idx];
    group_light_cmd_t cmd = {
        .set_power = true,
        .power = sc->power,
    };
    if (sc->power) {
        cmd.set_brightness = true;
        cmd.brightness_pct = sc->brightness_pct;
        if (sc->color) {
            cmd.set_hue = true;
            cmd.hue = sc->hue;
            cmd.set_saturation = true;
            cmd.saturation_pct = sc->saturation_pct;
        } else {
            cmd.set_cct = true;
            cmd.cct_kelvin = sc->cct_kelvin;
        }
    }
    run_scene(2, (int)idx, &cmd, sc->name);
}

static void on_delete_scene(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    if (idx >= s_user_count) return;
    group_scene_reindex(2, (int)idx);
    for (size_t i = idx + 1; i < s_user_count; i++) {
        s_user_scenes[i - 1] = s_user_scenes[i];
    }
    s_user_count--;
    memset(&s_user_scenes[s_user_count], 0, sizeof(s_user_scenes[0]));
    if (!save_user_scenes()) {
        load_user_scenes();
        fill_grid();
        set_status("Couldn't delete the scene");
        return;
    }
    fill_grid();
    set_status("Scene deleted");
}

static void on_swipe_sized(lv_event_t *e)
{
    lv_obj_t *swipe = lv_event_get_target(e);
    lv_obj_t *card = lv_obj_get_child(swipe, 0);
    int32_t w = lv_obj_get_content_width(swipe);
    if (card && w > 0 && lv_obj_get_width(card) != w) lv_obj_set_width(card, w);
}

static lv_obj_t *make_saved_card(lv_obj_t *parent, size_t index)
{
    const user_scene_t *sc = &s_user_scenes[index];
    char info[48];
    scene_summary(sc, info, sizeof(info));

    lv_obj_t *swipe = lv_obj_create(parent);
    lv_obj_remove_style_all(swipe);
    lv_obj_set_size(swipe, SCENE_CARD_W, SCENE_CARD_H);
    lv_obj_set_style_radius(swipe, 20, 0);
    lv_obj_set_style_clip_corner(swipe, true, 0);
    lv_obj_set_style_bg_opa(swipe, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollbar_mode(swipe, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(swipe, LV_DIR_HOR);
    lv_obj_set_scroll_snap_x(swipe, LV_SCROLL_SNAP_END);
    lv_obj_add_flag(swipe, LV_OBJ_FLAG_SCROLL_CHAIN_VER);
    lv_obj_remove_flag(swipe, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_set_flex_flow(swipe, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_all(swipe, 0, 0);
    lv_obj_set_style_pad_column(swipe, 0, 0);
    lv_obj_add_event_cb(swipe, on_swipe_sized, LV_EVENT_SIZE_CHANGED, NULL);

    bool active = group_scene_is(2, (int)index);
    lv_obj_t *card = lv_button_create(swipe);
    lv_obj_set_size(card, SCENE_CARD_W, LV_PCT(100));
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(SCENE_ACCENT), 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(card, on_saved_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)index);

    lv_obj_t *glyph = lv_label_create(card);
    int icon_i = (sc->icon >= 0 && sc->icon < SCENE_ICON_PRESET_COUNT) ? sc->icon : 0;
    lv_label_set_text(glyph, scene_icon_presets[icon_i]);
    lv_obj_set_style_text_font(glyph, UI_ICON_FONT_M, 0);
    lv_obj_align(glyph, LV_ALIGN_TOP_LEFT, 0, 0);
    mark_scene_icon(card, glyph, active);

    lv_obj_t *title = lv_label_create(card);
    lv_label_set_text(title, sc->name);
    lv_obj_set_width(title, SCENE_CARD_W - 36);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(title, text_has_cjk(sc->name) ? &ui_font_name_32 : &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 40);

    lv_obj_t *sub = lv_label_create(card);
    lv_label_set_text(sub, info);
    lv_obj_set_width(sub, SCENE_CARD_W - 44);
    lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(sub, UI_COLOR_TEXT_DIM, 0);
    lv_obj_align(sub, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    if (sc->power && sc->color) {
        lv_obj_t *chip = ui_color_chip(card, sc->hue, sc->saturation_pct);
        lv_obj_align(chip, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
        lv_obj_set_width(sub, SCENE_CARD_W - 88);
    }

    lv_obj_t *del = lv_button_create(swipe);
    lv_obj_set_size(del, SCENE_DELETE_W, LV_PCT(100));
    lv_obj_set_style_radius(del, 0, 0);
    lv_obj_set_style_bg_color(del, lv_color_hex(0xFF3B30), 0);
    lv_obj_set_style_bg_opa(del, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(del, 0, 0);
    lv_obj_add_event_cb(del, on_delete_scene, LV_EVENT_CLICKED, (void *)(uintptr_t)index);
    lv_obj_t *dl = lv_label_create(del);
    lv_label_set_text(dl, "Delete");
    lv_obj_set_style_text_color(dl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(dl, &lv_font_montserrat_24, 0);
    lv_obj_center(dl);
    return swipe;
}

static void on_scene_cancel(lv_event_t *e)
{
    (void)e;
    close_scene_modal();
}

static lv_obj_t *s_busy;
static char s_pending_name[USER_SCENE_LEN];

static void hide_scene_busy(void)
{
    if (s_busy && lv_obj_is_valid(s_busy)) lv_obj_delete(s_busy);
    s_busy = NULL;
}

static void show_scene_busy(const char *text)
{
    hide_scene_busy();
    s_busy = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_busy);
    lv_obj_set_size(s_busy, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_busy, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_busy, LV_OPA_50, 0);
    lv_obj_add_flag(s_busy, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_busy, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *spin = lv_spinner_create(s_busy);
    lv_obj_set_size(spin, 84, 84);
    lv_spinner_set_anim_params(spin, 900, 70);
    lv_obj_set_style_arc_width(spin, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_width(spin, 8, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0x2A3348), LV_PART_MAIN);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0xFFB443), LV_PART_INDICATOR);
    lv_obj_align(spin, LV_ALIGN_CENTER, 0, -16);

    lv_obj_t *lbl = lv_label_create(s_busy);
    lv_label_set_text(lbl, text ? text : "Saving");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 48);
    lv_obj_move_foreground(s_busy);
}

static void scene_save_commit(lv_timer_t *t)
{
    (void)t;
    s_save_timer = NULL;
    hide_scene_busy();
    if (s_user_count >= USER_SCENE_MAX) {
        close_scene_modal();
        set_status("Scene list is full");
        return;
    }
    user_scene_t *sc = &s_user_scenes[s_user_count];
    memset(sc, 0, sizeof(*sc));
    memcpy(sc->name, s_pending_name, strlen(s_pending_name) + 1);
    sc->power = s_draft_power;
    sc->brightness_pct = s_draft_bri;
    sc->color = s_draft_color;
    sc->cct_kelvin = s_draft_cct;
    sc->hue = s_draft_hue;
    sc->saturation_pct = s_draft_sat;
    sc->icon = s_draft_icon;
    clamp_scene(sc);
    s_user_count++;
    if (!save_user_scenes()) {
        s_user_count--;
        memset(sc, 0, sizeof(*sc));
        close_scene_modal();
        set_status("Couldn't save the scene");
        return;
    }
    close_scene_modal();
    fill_grid();
    set_status("Scene saved");
}

static void on_scene_save(lv_event_t *e)
{
    (void)e;
    if (s_save_timer) return;
    hide_keyboard();
    const char *raw = s_name_input ? lv_textarea_get_text(s_name_input) : NULL;
    copy_scene_name(s_pending_name, sizeof(s_pending_name), raw);
    if (!s_pending_name[0]) {
        show_notice("Name required", "Enter a scene name.");
        return;
    }
    if (s_user_count >= USER_SCENE_MAX) {
        close_scene_modal();
        set_status("Scene list is full");
        return;
    }
    if (scene_name_taken(s_pending_name)) {
        show_notice("Name already used",
                    "A scene with this name already exists. Choose another name.");
        return;
    }
    show_scene_busy("Saving");
    s_save_timer = lv_timer_create(scene_save_commit, 400, NULL);
    lv_timer_set_repeat_count(s_save_timer, 1);
}

static void show_keyboard(void)
{
    if (s_kb || !s_name_input || !lv_obj_is_valid(s_name_input)) return;
    s_kb = lv_keyboard_create(lv_layer_top());
    lv_obj_set_size(s_kb, LV_PCT(100), 380);
    lv_obj_set_style_text_font(s_kb, &lv_font_montserrat_24, LV_PART_ITEMS);
    lv_keyboard_set_textarea(s_kb, s_name_input);
    lv_obj_align(s_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
}

static void on_name_focused(lv_event_t *e)
{
    (void)e;
    show_keyboard();
}

static void on_name_cancel(lv_event_t *e)
{
    (void)e;
    hide_keyboard();
}

static int snap_cct(int v)
{
    int s = 2200 + ((v - 2200 + 50) / 100) * 100;
    if (s < 2200) s = 2200;
    if (s > 6500) s = 6500;
    return s;
}

static void show_level_controls(bool on)
{
    if (s_bri_box && lv_obj_is_valid(s_bri_box)) {
        if (on) lv_obj_remove_flag(s_bri_box, LV_OBJ_FLAG_HIDDEN);
        else    lv_obj_add_flag(s_bri_box, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_mode_row && lv_obj_is_valid(s_mode_row)) {
        if (on) lv_obj_remove_flag(s_mode_row, LV_OBJ_FLAG_HIDDEN);
        else    lv_obj_add_flag(s_mode_row, LV_OBJ_FLAG_HIDDEN);
    }
    if (!on) {
        if (s_cct_box && lv_obj_is_valid(s_cct_box)) lv_obj_add_flag(s_cct_box, LV_OBJ_FLAG_HIDDEN);
        if (s_hue_box && lv_obj_is_valid(s_hue_box)) lv_obj_add_flag(s_hue_box, LV_OBJ_FLAG_HIDDEN);
        if (s_sat_box && lv_obj_is_valid(s_sat_box)) lv_obj_add_flag(s_sat_box, LV_OBJ_FLAG_HIDDEN);
    } else {
        show_draft_color(s_draft_color);
    }
}

static void on_draft_power(lv_event_t *e)
{
    s_draft_power = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
    show_level_controls(s_draft_power);
}

static void on_draft_bri(lv_event_t *e)
{
    s_draft_bri = (int)lv_slider_get_value(lv_event_get_target_obj(e));
    if (s_bri_lbl && lv_obj_is_valid(s_bri_lbl)) {
        lv_label_set_text_fmt(s_bri_lbl, "%d%%", s_draft_bri);
    }
}

static void on_draft_cct(lv_event_t *e)
{
    s_draft_cct = snap_cct((int)lv_slider_get_value(lv_event_get_target_obj(e)));
    if (s_cct_lbl && lv_obj_is_valid(s_cct_lbl)) {
        lv_label_set_text_fmt(s_cct_lbl, "%dK", s_draft_cct);
    }
}

static void on_draft_hue(lv_event_t *e)
{
    s_draft_hue = (int)lv_slider_get_value(lv_event_get_target_obj(e));
    if (s_hue_lbl && lv_obj_is_valid(s_hue_lbl)) {
        lv_label_set_text_fmt(s_hue_lbl, "%d deg", s_draft_hue);
    }
}

static void on_draft_sat(lv_event_t *e)
{
    s_draft_sat = (int)lv_slider_get_value(lv_event_get_target_obj(e));
    if (s_sat_lbl && lv_obj_is_valid(s_sat_lbl)) {
        lv_label_set_text_fmt(s_sat_lbl, "%d%%", s_draft_sat);
    }
}

static void style_tab(lv_obj_t *btn, bool active)
{
    if (!btn || !lv_obj_is_valid(btn)) return;
    lv_obj_set_style_bg_color(btn, active ? lv_color_hex(0x2C313C) : lv_color_hex(0x161920), 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(SCENE_ACCENT), 0);
    lv_obj_set_style_border_width(btn, active ? 1 : 0, 0);
    lv_obj_t *lbl = lv_obj_get_child(btn, 0);
    if (lbl) lv_obj_set_style_text_color(lbl, active ? UI_COLOR_TEXT : UI_COLOR_TEXT_DIM, 0);
}

static void show_draft_color(bool color)
{
    s_draft_color = color;
    if (s_cct_box && lv_obj_is_valid(s_cct_box)) {
        if (color) lv_obj_add_flag(s_cct_box, LV_OBJ_FLAG_HIDDEN);
        else       lv_obj_remove_flag(s_cct_box, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_hue_box && lv_obj_is_valid(s_hue_box)) {
        if (color) lv_obj_remove_flag(s_hue_box, LV_OBJ_FLAG_HIDDEN);
        else       lv_obj_add_flag(s_hue_box, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_sat_box && lv_obj_is_valid(s_sat_box)) {
        if (color) lv_obj_remove_flag(s_sat_box, LV_OBJ_FLAG_HIDDEN);
        else       lv_obj_add_flag(s_sat_box, LV_OBJ_FLAG_HIDDEN);
    }
    style_tab(s_tab_cct, !color);
    style_tab(s_tab_color, color);
}

static void on_mode_cct(lv_event_t *e)
{
    (void)e;
    hide_keyboard();
    show_draft_color(false);
}

static void on_mode_color(lv_event_t *e)
{
    (void)e;
    hide_keyboard();
    show_draft_color(true);
}

static lv_obj_t *editor_slider(lv_obj_t *parent, const char *caption, lv_obj_t **value_lbl,
                               int min_v, int max_v, int value, ui_slider_kind_t kind,
                               lv_event_cb_t cb)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, LV_PCT(100));
    lv_obj_set_height(box, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, 8, 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *head = lv_obj_create(box);
    lv_obj_remove_style_all(head);
    lv_obj_set_width(head, LV_PCT(100));
    lv_obj_set_height(head, 36);
    lv_obj_remove_flag(head, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *n = lv_label_create(head);
    lv_label_set_text(n, caption);
    lv_obj_set_style_text_font(n, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(n, UI_COLOR_TEXT_DIM, 0);
    lv_obj_align(n, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *v = lv_label_create(head);
    lv_obj_set_style_text_font(v, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(v, lv_color_hex(SCENE_ACCENT), 0);
    lv_obj_align(v, LV_ALIGN_RIGHT_MID, 0, 0);
    *value_lbl = v;

    lv_obj_t *slider = lv_slider_create(box);
    lv_obj_set_width(slider, LV_PCT(100));
    lv_slider_set_range(slider, min_v, max_v);
    lv_slider_set_value(slider, value, LV_ANIM_OFF);
    ui_theme_style_gradient_slider(slider, kind);
    lv_obj_set_height(slider, 44);
    lv_obj_set_ext_click_area(slider, 16);
    lv_obj_add_event_cb(slider, cb, LV_EVENT_VALUE_CHANGED, NULL);
    return box;
}

static lv_obj_t *make_tab(lv_obj_t *parent, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_height(btn, 56);
    lv_obj_set_flex_grow(btn, 1);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_center(lbl);
    return btn;
}

static void paint_draft_icons(void)
{
    for (int i = 0; i < SCENE_ICON_PRESET_COUNT; i++) {
        lv_obj_t *b = s_icon_btns[i];
        if (!b || !lv_obj_is_valid(b)) continue;
        bool on = i == s_draft_icon;
        lv_obj_set_style_bg_color(b, on ? UI_COLOR_ACCENT_DIM : UI_COLOR_SURFACE_HI, 0);
        lv_obj_set_style_border_color(b, on ? UI_COLOR_ACCENT : UI_COLOR_BORDER, 0);
        lv_obj_set_style_border_width(b, on ? 3 : 1, 0);
    }
}

static void on_draft_icon(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= SCENE_ICON_PRESET_COUNT) return;
    s_draft_icon = i;
    paint_draft_icons();
}

static void on_add_scene(lv_event_t *e)
{
    (void)e;
    if (s_modal) return;
    if (s_user_count >= USER_SCENE_MAX) {
        set_status("Scene list is full");
        return;
    }
    s_draft_power = true;
    s_draft_bri = 50;
    s_draft_color = false;
    s_draft_cct = 2700;
    s_draft_hue = 30;
    s_draft_sat = 80;
    s_draft_icon = preset_index(ICON_SCENE_AWAY);

    s_dim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_dim, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_dim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_dim, LV_OPA_50, 0);
    lv_obj_set_style_border_width(s_dim, 0, 0);
    lv_obj_set_style_radius(s_dim, 0, 0);
    lv_obj_remove_flag(s_dim, LV_OBJ_FLAG_SCROLLABLE);

    s_modal = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_modal, 1140, 700);
    lv_obj_align(s_modal, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_modal, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_modal, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_modal, 24, 0);
    lv_obj_set_style_border_width(s_modal, 0, 0);
    lv_obj_set_style_pad_all(s_modal, 28, 0);
    lv_obj_set_flex_flow(s_modal, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_modal, 16, 0);
    lv_obj_set_scroll_dir(s_modal, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_modal, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *title = lv_label_create(s_modal);
    lv_label_set_text(title, "New scene");
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_32, 0);

    s_name_input = lv_textarea_create(s_modal);
    lv_obj_set_width(s_name_input, LV_PCT(100));
    lv_obj_set_height(s_name_input, 80);
    lv_textarea_set_one_line(s_name_input, true);
    lv_textarea_set_max_length(s_name_input, USER_SCENE_LEN - 1);
    lv_textarea_set_placeholder_text(s_name_input, "Scene name");
    lv_obj_set_style_text_font(s_name_input, &ui_font_name_32, 0);
    lv_obj_set_style_text_color(s_name_input, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_color(s_name_input, UI_COLOR_SURFACE_HI, 0);
    lv_obj_add_event_cb(s_name_input, on_name_cancel, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_name_input, on_name_cancel, LV_EVENT_CANCEL, NULL);
    lv_obj_add_event_cb(s_name_input, on_name_focused, LV_EVENT_FOCUSED, NULL);
    lv_obj_add_event_cb(s_name_input, on_name_focused, LV_EVENT_CLICKED, NULL);

    lv_obj_t *icon_cap = lv_label_create(s_modal);
    lv_label_set_text(icon_cap, "Icon");
    lv_obj_set_style_text_font(icon_cap, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(icon_cap, UI_COLOR_TEXT, 0);

    lv_obj_t *icon_row = lv_obj_create(s_modal);
    lv_obj_remove_style_all(icon_row);
    lv_obj_set_width(icon_row, LV_PCT(100));
    lv_obj_set_height(icon_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(icon_row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(icon_row, 10, 0);
    lv_obj_set_style_pad_row(icon_row, 10, 0);
    for (int i = 0; i < SCENE_ICON_PRESET_COUNT; i++) {
        lv_obj_t *b = lv_button_create(icon_row);
        lv_obj_set_size(b, 64, 64);
        lv_obj_set_style_radius(b, 14, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_add_event_cb(b, on_draft_icon, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *g = lv_label_create(b);
        lv_label_set_text(g, scene_icon_presets[i]);
        lv_obj_set_style_text_font(g, UI_ICON_FONT_M, 0);
        lv_obj_set_style_text_color(g, UI_COLOR_TEXT, 0);
        lv_obj_center(g);
        s_icon_btns[i] = b;
    }
    paint_draft_icons();

    lv_obj_t *power_row = lv_obj_create(s_modal);
    lv_obj_remove_style_all(power_row);
    lv_obj_set_width(power_row, LV_PCT(100));
    lv_obj_set_height(power_row, 64);
    lv_obj_set_flex_flow(power_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(power_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(power_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *pl = lv_label_create(power_row);
    lv_label_set_text(pl, "Power");
    lv_obj_set_style_text_font(pl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(pl, UI_COLOR_TEXT, 0);
    lv_obj_t *sw = lv_switch_create(power_row);
    lv_obj_set_size(sw, 84, 46);
    lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sw, lv_color_hex(0x34C759), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, on_draft_power, LV_EVENT_VALUE_CHANGED, NULL);

    s_bri_box = editor_slider(s_modal, "Brightness", &s_bri_lbl, 0, 100, s_draft_bri,
                              UI_SLIDER_KIND_BRIGHTNESS, on_draft_bri);
    lv_label_set_text_fmt(s_bri_lbl, "%d%%", s_draft_bri);

    s_mode_row = lv_obj_create(s_modal);
    lv_obj_t *modes = s_mode_row;
    lv_obj_remove_style_all(modes);
    lv_obj_set_width(modes, LV_PCT(100));
    lv_obj_set_height(modes, 56);
    lv_obj_set_flex_flow(modes, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(modes, 12, 0);
    lv_obj_remove_flag(modes, LV_OBJ_FLAG_SCROLLABLE);
    s_tab_cct = make_tab(modes, "CCT", on_mode_cct);
    s_tab_color = make_tab(modes, "Color", on_mode_color);

    s_cct_box = editor_slider(s_modal, "Color temperature", &s_cct_lbl, 2200, 6500, s_draft_cct,
                              UI_SLIDER_KIND_CCT, on_draft_cct);
    lv_label_set_text_fmt(s_cct_lbl, "%dK", s_draft_cct);
    s_hue_box = editor_slider(s_modal, "Hue", &s_hue_lbl, 0, 360, s_draft_hue,
                              UI_SLIDER_KIND_HUE, on_draft_hue);
    lv_label_set_text_fmt(s_hue_lbl, "%d deg", s_draft_hue);
    s_sat_box = editor_slider(s_modal, "Saturation", &s_sat_lbl, 0, 100, s_draft_sat,
                              UI_SLIDER_KIND_SATURATION, on_draft_sat);
    lv_label_set_text_fmt(s_sat_lbl, "%d%%", s_draft_sat);
    show_draft_color(false);

    lv_obj_t *spacer = lv_obj_create(s_modal);
    lv_obj_remove_style_all(spacer);
    lv_obj_set_width(spacer, LV_PCT(100));
    lv_obj_set_height(spacer, 12);
    lv_obj_set_flex_grow(spacer, 1);
    lv_obj_remove_flag(spacer, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *row = lv_obj_create(s_modal);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 72);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 20, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *cancel = lv_button_create(row);
    lv_obj_set_width(cancel, 0);
    lv_obj_set_height(cancel, 72);
    lv_obj_set_flex_grow(cancel, 1);
    lv_obj_set_style_radius(cancel, 16, 0);
    lv_obj_set_style_bg_color(cancel, UI_COLOR_SURFACE_HI, 0);
    lv_obj_set_style_shadow_width(cancel, 0, 0);
    lv_obj_add_event_cb(cancel, on_scene_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(cancel);
    lv_label_set_text(cl, "Cancel");
    lv_obj_set_style_text_font(cl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(cl, UI_COLOR_TEXT, 0);
    lv_obj_center(cl);

    lv_obj_t *ok = lv_button_create(row);
    lv_obj_set_width(ok, 0);
    lv_obj_set_height(ok, 72);
    lv_obj_set_flex_grow(ok, 1);
    lv_obj_set_style_radius(ok, 16, 0);
    lv_obj_set_style_bg_color(ok, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_shadow_width(ok, 0, 0);
    lv_obj_add_event_cb(ok, on_scene_save, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ol = lv_label_create(ok);
    lv_label_set_text(ol, "Save");
    lv_obj_set_style_text_color(ol, lv_color_hex(0x0B0E14), 0);
    lv_obj_set_style_text_font(ol, &lv_font_montserrat_24, 0);
    lv_obj_center(ol);
}

static lv_obj_t *make_add_card(lv_obj_t *parent)
{
    lv_obj_t *card = lv_button_create(parent);
    lv_obj_set_size(card, SCENE_CARD_W, SCENE_CARD_H);
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(SCENE_ACCENT), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_add_event_cb(card, on_add_scene, LV_EVENT_CLICKED, NULL);

    lv_obj_t *plus = lv_label_create(card);
    lv_label_set_text(plus, "+");
    lv_obj_set_style_text_font(plus, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(plus, lv_color_hex(SCENE_ACCENT), 0);
    lv_obj_center(plus);
    return card;
}

static void add_scene_room(const char *key, const char *name, char **ids, size_t n)
{
    if (!key || !key[0] || s_scene_room_n >= SCENE_ROOM_MAX) return;
    scene_room_t *room = &s_scene_rooms[s_scene_room_n++];
    memset(room, 0, sizeof(*room));
    snprintf(room->key, sizeof(room->key), "%s", key);
    snprintf(room->name, sizeof(room->name), "%s", (name && name[0]) ? name : "Room");
    room->ids = ids;
    room->ids_n = n;
}

static void load_scene_rooms(void)
{
    s_scene_room_n = 0;
    if (s_scene_homes) rmaker_home_array_free(s_scene_homes, s_scene_homes_n);
    s_scene_homes = NULL;
    s_scene_homes_n = 0;
    ui_homes_copy(&s_scene_homes, &s_scene_homes_n);
    add_scene_room("all", "All", NULL, 0);
    for (size_t i = 0; i < s_scene_homes_n; i++) {
        rmaker_home_t *home = &s_scene_homes[i];
        if (!home->is_home && home->id) {
            add_scene_room(home->id, home->name, home->node_ids, home->node_ids_count);
        }
        for (size_t r = 0; r < home->rooms_count; r++) {
            if (!home->rooms[r].id) continue;
            add_scene_room(home->rooms[r].id, home->rooms[r].name,
                           home->rooms[r].node_ids, home->rooms[r].node_ids_count);
        }
    }
}

static void paint_room_status(void)
{
    if (!s_status || !lv_obj_is_valid(s_status)) return;
    const char *room = "All";
    if (s_scene_room_sel >= 0 && (size_t)s_scene_room_sel < s_scene_room_n) {
        room = s_scene_rooms[s_scene_room_sel].name;
    }
    int kind = 0;
    int index = -1;
    group_scene_active(&kind, &index);
    const char *scene = NULL;
    if (kind == 1) {
        size_t count = 0;
        const group_preset_t *presets = group_presets(&count);
        if (index >= 0 && (size_t)index < count) scene = presets[index].name;
    } else if (kind == 2 && index >= 0 && (size_t)index < s_user_count) {
        scene = s_user_scenes[index].name;
    }
    if (scene && scene[0]) lv_label_set_text_fmt(s_status, "%s  ·  %s", room, scene);
    else lv_label_set_text(s_status, room);
}

static void apply_room_choice(int index)
{
    if (index < 0 || (size_t)index >= s_scene_room_n) return;
    s_scene_room_sel = index;
    scene_room_t *room = &s_scene_rooms[index];
    group_scene_set_room(room->key);
    if (strcmp(room->key, "all") == 0) group_control_clear_filter();
    else group_control_set_filter((const char **)room->ids, room->ids_n);
}

static void restyle_room_chips(void)
{
    if (!s_room_row || !lv_obj_is_valid(s_room_row)) return;
    uint32_t n = lv_obj_get_child_count(s_room_row);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *btn = lv_obj_get_child(s_room_row, (int32_t)i);
        int idx = (int)(intptr_t)lv_obj_get_user_data(btn);
        bool on = idx == s_scene_room_sel;
        lv_obj_set_style_bg_color(btn, on ? lv_color_hex(0x3A2E22) : UI_COLOR_SURFACE, 0);
        lv_obj_set_style_border_color(btn, on ? lv_color_hex(SCENE_ACCENT) : UI_COLOR_BORDER, 0);
        lv_obj_set_style_border_width(btn, on ? 2 : 1, 0);
    }
}

static void on_room_clicked(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    apply_room_choice(idx);
    restyle_room_chips();
    fill_grid();
    paint_room_status();
}

static void build_room_row(lv_obj_t *screen)
{
    load_scene_rooms();
    s_room_row = lv_obj_create(screen);
    lv_obj_remove_style_all(s_room_row);
    lv_obj_set_size(s_room_row, LV_PCT(100), 72);
    lv_obj_align(s_room_row, LV_ALIGN_TOP_MID, 0, 152);
    lv_obj_set_flex_flow(s_room_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_room_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_room_row, 10, 0);
    lv_obj_add_flag(s_room_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_room_row, LV_DIR_HOR);
    lv_obj_set_scrollbar_mode(s_room_row, LV_SCROLLBAR_MODE_OFF);

    const char *cur = group_scene_room();
    s_scene_room_sel = 0;
    for (size_t i = 0; i < s_scene_room_n; i++) {
        if (cur && strcmp(s_scene_rooms[i].key, cur) == 0) s_scene_room_sel = (int)i;
        const char *shown = s_scene_rooms[i].name;
        const lv_font_t *font = text_has_cjk(shown) ? &ui_font_name_32 : &lv_font_montserrat_24;
        lv_point_t sz = {0, 0};
        lv_text_get_size(&sz, shown, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
        if (sz.x < 1) sz.x = 24;
        int bw = 32 + sz.x + 8;

        lv_obj_t *btn = lv_button_create(s_room_row);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_set_height(btn, 64);
        lv_obj_set_width(btn, bw);
        lv_obj_set_style_radius(btn, 28, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_add_event_cb(btn, on_room_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *lbl = lv_label_create(btn);
        lv_label_set_text(lbl, shown);
        lv_obj_set_style_text_font(lbl, font, 0);
        lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
        lv_obj_center(lbl);
    }
    apply_room_choice(s_scene_room_sel);
    restyle_room_chips();
}

static void fill_grid(void)
{
    if (!s_grid || !lv_obj_is_valid(s_grid)) return;
    lv_obj_clean(s_grid);
    size_t count = 0;
    const group_preset_t *presets = group_presets(&count);
    size_t icons = sizeof(s_icons) / sizeof(s_icons[0]);
    for (size_t i = 0; i < count; i++) {
        make_preset_card(s_grid, &presets[i], i < icons ? s_icons[i] : ICON_HOME, (int)i);
    }
    for (size_t i = 0; i < s_user_count; i++) {
        make_saved_card(s_grid, i);
    }
    make_add_card(s_grid);
}

void ui_show_scenes(void)
{
    ui_set_settings_back(ui_show_scenes);
    bsp_display_lock(0);

    s_screen = lv_obj_create(NULL);
    ui_theme_apply_root(s_screen);
    ui_theme_add_accent_strip(s_screen, lv_color_hex(SCENE_ACCENT));
    lv_obj_add_event_cb(s_screen, on_screen_deleted, LV_EVENT_DELETE, NULL);

    ui_status_bar_create(s_screen, "Home  >  Scenes");

    lv_obj_t *back = ui_theme_make_back_btn(s_screen, on_back_clicked);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 0, 80);

    lv_obj_t *reload = lv_button_create(s_screen);
    ui_theme_style_back_btn(reload);
    lv_obj_align(reload, LV_ALIGN_TOP_RIGHT, 0, 80);
    lv_obj_add_event_cb(reload, on_reload_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *reload_lbl = lv_label_create(reload);
    lv_label_set_text(reload_lbl, "Reload");
    lv_obj_center(reload_lbl);

    lv_obj_t *title = lv_label_create(s_screen);
    lv_label_set_text(title, "Scenes");
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_32, 0);
    lv_obj_align_to(title, back, LV_ALIGN_OUT_RIGHT_MID, 24, 0);

    build_room_row(s_screen);

    s_grid = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_grid);
    lv_obj_set_size(s_grid, LV_PCT(100), 360);
    lv_obj_align(s_grid, LV_ALIGN_TOP_MID, 0, 232);
    lv_obj_set_flex_flow(s_grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(s_grid, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(s_grid, 12, 0);
    lv_obj_set_style_pad_row(s_grid, 12, 0);
    lv_obj_set_scroll_dir(s_grid, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_grid, LV_SCROLLBAR_MODE_OFF);
    load_user_scenes();
    fill_grid();

    s_status = lv_label_create(s_screen);
    lv_obj_set_style_text_color(s_status, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(s_status, &ui_font_name_32, 0);
    lv_obj_align(s_status, LV_ALIGN_BOTTOM_MID, 0, 4);
    paint_room_status();

    rmaker_data_subscribe(on_data_changed, NULL);
    group_scenes_seed_if_needed();

    ui_nav_load(s_screen);
    bsp_display_unlock();
}
