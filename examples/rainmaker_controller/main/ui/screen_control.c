#include "ui.h"
#include "ui_nav.h"
#include "ui_prefetch.h"
#include "screen_welcome.h"
#include "theme.h"
#include "icons.h"
#include "status_bar.h"
#include "group_params.h"
#include "device_style.h"
#include "scene_style.h"
#include "rmaker_data.h"

#include "bsp/m5stack_tab5.h"
#include "esp_log.h"
#include "esp_rmaker_core.h"
#include "esp_timer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "ui_control";

/* Matches the home Control card after it swapped with Scenes. */
#define CONTROL_THEME 0xE91E63

LV_FONT_DECLARE(ui_font_name_32);

static const char *s_scene_icons[] = {
    ICON_SCENE_AWAY,
    ICON_HOME,
    ICON_SCENE_READING,
    ICON_SCENE_MORNING,
    ICON_SCENE_EVENING,
};

typedef struct {
    int kind;        /* 0 all, 1 home, 2 room */
    int home_index;
    int room_index;
} pill_ref_t;

typedef struct {
    uint32_t epoch;
    rmaker_home_t *homes;
    size_t count;
    esp_err_t err;
} homes_res_t;

static lv_obj_t *s_screen;
static lv_obj_t *s_body;
static lv_obj_t *s_scope;
static lv_obj_t *s_status;
static lv_obj_t *s_power;
static lv_obj_t *s_dev_grid;
static lv_obj_t *s_pad;
static lv_obj_t *s_knob;
static lv_obj_t *s_group_row;
static lv_obj_t *s_scene_row;
static lv_obj_t *s_cct_row;
static lv_obj_t *s_hue_row;
static lv_obj_t *s_cct_val;
static lv_obj_t *s_hue_val;
static lv_obj_t *s_bri_val;
static lv_obj_t *s_cct_slider;
static lv_obj_t *s_mode_cct;
static lv_obj_t *s_mode_color;

static rmaker_home_t *s_homes;
static size_t s_homes_count;
static uint32_t s_epoch;
static int s_sel_kind;
static int s_sel_home;
static int s_sel_room;
static size_t s_preset_n;
static bool s_color_mode;
static bool s_syncing;
static bool s_power_hold;
static bool s_power_hold_on;
static int64_t s_power_hold_until;
static int s_bri = 50;
static int s_cct = 2700;
static int s_hue = 30;
static int s_sat = 100;

#define LIMIT_MAX 64
static char *s_limit_ids[LIMIT_MAX];
static size_t s_limit_n;
static bool s_limit;

static lv_obj_t *s_spin;
static lv_timer_t *s_refresh_timer;
static bool s_reloading;
static bool s_nodes_done;
static bool s_homes_done;

static void hide_control_spin(void)
{
    if (s_spin && lv_obj_is_valid(s_spin)) lv_obj_delete(s_spin);
    s_spin = NULL;
}

static void show_control_spin(void)
{
    hide_control_spin();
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
    lv_obj_set_style_arc_color(spin, lv_color_hex(CONTROL_THEME), LV_PART_INDICATOR);
    lv_obj_align(spin, LV_ALIGN_CENTER, 0, -16);

    lv_obj_t *lbl = lv_label_create(s_spin);
    lv_label_set_text(lbl, "Refreshing");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 48);
    lv_obj_move_foreground(s_spin);
}

static void finish_control_reload(void)
{
    if (!s_reloading || !s_nodes_done || !s_homes_done) return;
    s_reloading = false;
    hide_control_spin();
}

static void refresh_devices(void);
static void sync_power_switch(void);

static void refresh_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    s_refresh_timer = NULL;
    if (ui_welcome_is_active()) return;
    if (!s_screen || !lv_obj_is_valid(s_screen)) return;
    if (lv_screen_active() != s_screen) return;
    sync_power_switch();
    refresh_devices();
}

static void schedule_devices_refresh(void)
{
    if (s_refresh_timer) {
        lv_timer_reset(s_refresh_timer);
        return;
    }
    s_refresh_timer = lv_timer_create(refresh_timer_cb, 120, NULL);
    if (s_refresh_timer) {
        lv_timer_set_repeat_count(s_refresh_timer, 1);
    } else {
        sync_power_switch();
        refresh_devices();
    }
}

static void clear_limit(void)
{
    for (size_t i = 0; i < s_limit_n; i++) free(s_limit_ids[i]);
    s_limit_n = 0;
    s_limit = false;
}

static void set_limit(char **ids, size_t n)
{
    clear_limit();
    s_limit = true;
    if (!ids) return;
    for (size_t i = 0; i < n && s_limit_n < LIMIT_MAX; i++) {
        if (!ids[i] || !ids[i][0]) continue;
        char *copy = strdup(ids[i]);
        if (copy) s_limit_ids[s_limit_n++] = copy;
    }
}

static bool id_allowed(const char *id)
{
    if (!s_limit) return true;
    if (!id) return false;
    for (size_t i = 0; i < s_limit_n; i++) {
        if (strcmp(s_limit_ids[i], id) == 0) return true;
    }
    return false;
}

static void post_lvgl(lv_async_cb_t fn, void *arg)
{
    bsp_display_lock(0);
    lv_async_call(fn, arg);
    bsp_display_unlock();
}

static bool device_is_light(const rmaker_device_t *dev)
{
    if (!dev) return false;
    if (dev->type) {
        for (const char *p = dev->type; *p; p++) {
            if ((p[0] == 'l' || p[0] == 'L') &&
                (p[1] == 'i' || p[1] == 'I') &&
                (p[2] == 'g' || p[2] == 'G') &&
                (p[3] == 'h' || p[3] == 'H') &&
                (p[4] == 't' || p[4] == 'T')) {
                return true;
            }
        }
    }
    for (size_t i = 0; i < dev->params_count; i++) {
        const char *t = dev->params[i].type;
        if (t && strcmp(t, "esp.param.brightness") == 0) return true;
    }
    return false;
}

static bool any_light_on(void)
{
    bool on = false;
    const char *self = esp_rmaker_get_node_id();
    rmaker_data_lock();
    size_t count = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&count);
    for (size_t i = 0; i < count && !on; i++) {
        const rmaker_node_t *n = &nodes[i];
        if (!n->online || !n->id) continue;
        if (self && strcmp(n->id, self) == 0) continue;
        if (!id_allowed(n->id)) continue;
        for (size_t d = 0; d < n->devices_count && !on; d++) {
            const rmaker_device_t *dev = &n->devices[d];
            if (!device_is_light(dev)) continue;
            for (size_t p = 0; p < dev->params_count; p++) {
                const rmaker_param_t *par = &dev->params[p];
                if (par->type && strcmp(par->type, "esp.param.power") == 0 && par->value.b) {
                    on = true;
                    break;
                }
            }
        }
    }
    rmaker_data_unlock();
    return on;
}

static void paint_power_switch(bool on)
{
    if (!s_power || !lv_obj_is_valid(s_power)) return;
    s_syncing = true;
    if (on) lv_obj_add_state(s_power, LV_STATE_CHECKED);
    else    lv_obj_remove_state(s_power, LV_STATE_CHECKED);
    s_syncing = false;
}

static void sync_power_switch(void)
{
    /* A turn-off used to be overwritten by the still-on cache (or a
     * params report that had not caught up yet), so the switch jumped
     * back to on. Keep the user's position until that window passes. */
    if (s_power_hold && esp_timer_get_time() < s_power_hold_until) {
        paint_power_switch(s_power_hold_on);
        return;
    }
    s_power_hold = false;
    paint_power_switch(any_light_on());
}

static void style_pill(lv_obj_t *btn, bool active)
{
    if (!btn) return;
    lv_obj_set_style_bg_color(btn, active ? lv_color_hex(0x3A2E22) : UI_COLOR_SURFACE, 0);
    lv_obj_set_style_border_color(btn, active ? lv_color_hex(CONTROL_THEME) : UI_COLOR_BORDER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    uint32_t n = lv_obj_get_child_count(btn);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *ch = lv_obj_get_child(btn, (int32_t)i);
        if (lv_obj_get_style_text_font(ch, 0) == UI_ICON_FONT_M) continue;
        lv_obj_set_style_text_color(ch, active ? UI_COLOR_TEXT : UI_COLOR_TEXT_DIM, 0);
    }
}

static void restyle_groups(void)
{
    if (!s_group_row || !lv_obj_is_valid(s_group_row)) return;
    uint32_t n = lv_obj_get_child_count(s_group_row);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *btn = lv_obj_get_child(s_group_row, i);
        pill_ref_t *ref = lv_obj_get_user_data(btn);
        bool active = ref && ref->kind == s_sel_kind &&
                      ref->home_index == s_sel_home &&
                      ref->room_index == s_sel_room;
        style_pill(btn, active);
    }
}

static void restyle_scenes(void)
{
    if (!s_scene_row || !lv_obj_is_valid(s_scene_row)) return;
    uint32_t n = lv_obj_get_child_count(s_scene_row);
    for (uint32_t i = 0; i < n; i++) {
        int kind = (size_t)i < s_preset_n ? 1 : 2;
        int index = kind == 1 ? (int)i : (int)i - (int)s_preset_n;
        style_pill(lv_obj_get_child(s_scene_row, i), group_scene_is(kind, index));
    }
}

static void set_scope_label(const char *text)
{
    if (!s_scope || !lv_obj_is_valid(s_scope)) return;
    lv_label_set_text(s_scope, (text && text[0]) ? text : "All devices");
}

static void select_group(int kind, int home_index, int room_index, bool change_scope)
{
    const char *label = "All devices";
    s_sel_kind = kind;
    s_sel_home = home_index;
    s_sel_room = room_index;

    if (kind == 0 || !s_homes || home_index < 0 || (size_t)home_index >= s_homes_count) {
        if (change_scope) {
            rmaker_data_set_scope(RMAKER_DATA_SCOPE_ALL_DEVICES, NULL, NULL, NULL, NULL);
        }
        group_control_clear_filter();
        clear_limit();
        s_sel_kind = 0;
        s_sel_home = -1;
        s_sel_room = -1;
    } else {
        rmaker_home_t *h = &s_homes[home_index];
        if (kind == 2 && room_index >= 0 && (size_t)room_index < h->rooms_count) {
            rmaker_room_t *r = &h->rooms[room_index];
            if (change_scope) {
                rmaker_data_set_scope(RMAKER_DATA_SCOPE_ROOM, h->id, h->name, r->id, r->name);
            }
            group_control_set_filter((const char **)r->node_ids, r->node_ids_count);
            set_limit(r->node_ids, r->node_ids_count);
            label = r->name;
        } else {
            if (change_scope) {
                rmaker_data_set_scope(RMAKER_DATA_SCOPE_HOME, h->id, h->name, NULL, NULL);
            }
            group_control_set_filter((const char **)h->node_ids, h->node_ids_count);
            set_limit(h->node_ids, h->node_ids_count);
            s_sel_kind = 1;
            s_sel_room = -1;
            label = h->name;
        }
    }
    set_scope_label(label);
    {
        char key[64] = "all";
        if (s_sel_kind == 2 && s_sel_home >= 0 && s_sel_room >= 0 &&
            (size_t)s_sel_home < s_homes_count &&
            (size_t)s_sel_room < s_homes[s_sel_home].rooms_count &&
            s_homes[s_sel_home].rooms[s_sel_room].id) {
            snprintf(key, sizeof(key), "%s", s_homes[s_sel_home].rooms[s_sel_room].id);
        } else if (s_sel_kind == 1 && s_sel_home >= 0 &&
                   (size_t)s_sel_home < s_homes_count && s_homes[s_sel_home].id) {
            snprintf(key, sizeof(key), "%s", s_homes[s_sel_home].id);
        }
        group_scene_set_room(key);
    }
    restyle_groups();
    restyle_scenes();
    refresh_devices();
}

static void show_color_mode(bool color);
static void paint_hue_label(void);
static void place_knob(void);

static void on_group_clicked(lv_event_t *e)
{
    pill_ref_t *ref = lv_event_get_user_data(e);
    if (!ref) return;
    select_group(ref->kind, ref->home_index, ref->room_index, false);
    sync_power_switch();
}

static void on_pill_delete(lv_event_t *e)
{
    free(lv_event_get_user_data(e));
}

static lv_obj_t *make_pill(lv_obj_t *parent, const char *text, const lv_font_t *font,
                           const char *icon, pill_ref_t *ref, lv_event_cb_t cb)
{
    const char *shown = (text && text[0]) ? text : "?";
    lv_point_t sz = {0, 0};
    lv_text_get_size(&sz, shown, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
    if (sz.x < 1) sz.x = 24;

    /* Fixed width so the flex row cannot squeeze the word down to "...". */
    const int icon_w = icon ? 40 : 0;
    const int gap = icon ? 8 : 0;
    const int bw = 16 * 2 + icon_w + gap + sz.x + 8;

    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_height(btn, 64);
    lv_obj_set_width(btn, bw);
    lv_obj_set_style_min_width(btn, bw, 0);
    lv_obj_set_style_radius(btn, 28, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btn, gap, 0);
    lv_obj_set_style_pad_hor(btn, 16, 0);
    lv_obj_set_style_pad_ver(btn, 0, 0);
    style_pill(btn, false);
    if (ref) {
        lv_obj_set_user_data(btn, ref);
        lv_obj_add_event_cb(btn, on_pill_delete, LV_EVENT_DELETE, ref);
    }
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, ref);

    if (icon) {
        lv_obj_t *glyph = lv_label_create(btn);
        lv_label_set_text(glyph, icon);
        lv_obj_set_style_text_font(glyph, UI_ICON_FONT_M, 0);
        lv_obj_set_style_text_color(glyph, lv_color_hex(CONTROL_THEME), 0);
    }

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, shown);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(lbl, sz.x + 4);
    if (sz.y > 0) lv_obj_set_height(lbl, sz.y);
    return btn;
}

static const lv_font_t *pill_font(const char *text)
{
    const unsigned char *p = (const unsigned char *)text;
    if (!p) return &lv_font_montserrat_24;
    while (*p) {
        if (*p >= 0x80) return &ui_font_name_32;
        p++;
    }
    return &lv_font_montserrat_24;
}

static void rebuild_groups(void)
{
    if (!s_group_row || !lv_obj_is_valid(s_group_row)) return;
    lv_obj_clean(s_group_row);

    pill_ref_t *all = calloc(1, sizeof(*all));
    if (all) {
        all->kind = 0;
        all->home_index = -1;
        all->room_index = -1;
        make_pill(s_group_row, "All", &lv_font_montserrat_24, NULL, all, on_group_clicked);
    }
    for (size_t i = 0; i < s_homes_count; i++) {
        /* Every provisioned device joins the Home group, so that group
         * is the same set as All. Keep the rooms under it. */
        if (!s_homes[i].is_home) {
            pill_ref_t *home = calloc(1, sizeof(*home));
            if (home) {
                home->kind = 1;
                home->home_index = (int)i;
                home->room_index = -1;
                make_pill(s_group_row, s_homes[i].name, pill_font(s_homes[i].name),
                          NULL, home, on_group_clicked);
            }
        }
        for (size_t r = 0; r < s_homes[i].rooms_count; r++) {
            pill_ref_t *room = calloc(1, sizeof(*room));
            if (!room) continue;
            room->kind = 2;
            room->home_index = (int)i;
            room->room_index = (int)r;
            const char *name = s_homes[i].rooms[r].name;
            make_pill(s_group_row, name, pill_font(name), NULL, room, on_group_clicked);
        }
    }
    restyle_groups();
}

static void match_current_scope(void)
{
    rmaker_data_scope_t scope;
    char home_id[64] = {0};
    char room_id[64] = {0};
    rmaker_data_lock();
    scope = rmaker_data_get_scope();
    const char *hid = rmaker_data_get_scope_home_id();
    const char *rid = rmaker_data_get_scope_room_id();
    if (hid) snprintf(home_id, sizeof(home_id), "%s", hid);
    if (rid) snprintf(room_id, sizeof(room_id), "%s", rid);
    rmaker_data_unlock();

    if (scope == RMAKER_DATA_SCOPE_ROOM && home_id[0] && room_id[0]) {
        for (size_t i = 0; i < s_homes_count; i++) {
            if (!s_homes[i].id || strcmp(s_homes[i].id, home_id) != 0) continue;
            for (size_t r = 0; r < s_homes[i].rooms_count; r++) {
                if (s_homes[i].rooms[r].id && strcmp(s_homes[i].rooms[r].id, room_id) == 0) {
                    select_group(2, (int)i, (int)r, false);
                    return;
                }
            }
        }
    } else if (scope == RMAKER_DATA_SCOPE_HOME && home_id[0]) {
        for (size_t i = 0; i < s_homes_count; i++) {
            if (s_homes[i].is_home) continue;
            if (s_homes[i].id && strcmp(s_homes[i].id, home_id) == 0) {
                select_group(1, (int)i, -1, false);
                return;
            }
        }
    }
    /* Home is not a chip. Land on All and widen the cache if a previous
     * visit left the scope on that home. */
    select_group(0, -1, -1, scope != RMAKER_DATA_SCOPE_ALL_DEVICES);
}

static bool adopt_cached_homes(void)
{
    rmaker_home_t *homes = NULL;
    size_t count = 0;
    if (!ui_homes_copy(&homes, &count)) return false;
    if (s_group_row && lv_obj_is_valid(s_group_row)) lv_obj_clean(s_group_row);
    if (s_homes) rmaker_home_array_free(s_homes, s_homes_count);
    s_homes = homes;
    s_homes_count = count;
    rebuild_groups();
    match_current_scope();
    sync_power_switch();
    return true;
}

void ui_control_apply_prefetch(void)
{
    if (ui_welcome_is_active()) return;
    if (!s_screen || !lv_obj_is_valid(s_screen)) return;
    if (lv_screen_active() != s_screen) return;
    adopt_cached_homes();
}

static void on_homes_lvgl(void *arg)
{
    homes_res_t *r = arg;
    if (!r) return;
    if (!s_screen || !lv_obj_is_valid(s_screen) || r->epoch != s_epoch) {
        if (r->homes) rmaker_home_array_free(r->homes, r->count);
        free(r);
        return;
    }
    if (s_group_row && lv_obj_is_valid(s_group_row)) lv_obj_clean(s_group_row);
    if (s_homes) rmaker_home_array_free(s_homes, s_homes_count);
    s_homes = r->homes;
    s_homes_count = r->count;
    free(r);
    rebuild_groups();
    match_current_scope();
    sync_power_switch();
    if (s_reloading) {
        s_homes_done = true;
        finish_control_reload();
    }
}

static void on_homes_fetched(rmaker_home_t *homes, size_t count, esp_err_t err, void *user)
{
    (void)user;
    if (err == ESP_OK) ui_homes_store(homes, count);
    homes_res_t *r = calloc(1, sizeof(*r));
    if (!r) {
        if (homes) rmaker_home_array_free(homes, count);
        return;
    }
    r->epoch = s_epoch;
    r->homes = homes;
    r->count = count;
    r->err = err;
    post_lvgl(on_homes_lvgl, r);
}

static void sync_scene_sliders(const group_light_cmd_t *cmd)
{
    if (!cmd) return;
    if (cmd->set_brightness) {
        s_bri = cmd->brightness_pct;
        if (s_bri_val) lv_label_set_text_fmt(s_bri_val, "%d%%", s_bri);
    }
    if (cmd->set_cct) {
        show_color_mode(false);
        s_cct = cmd->cct_kelvin;
        if (s_cct_val) lv_label_set_text_fmt(s_cct_val, "%dK", s_cct);
        if (s_cct_slider) lv_slider_set_value(s_cct_slider, s_cct, LV_ANIM_OFF);
    } else if (cmd->set_hue) {
        show_color_mode(true);
        s_hue = cmd->hue;
        s_sat = cmd->saturation_pct;
        paint_hue_label();
        place_knob();
    }
}

static void on_scene_clicked(lv_event_t *e)
{
    int packed = (int)(intptr_t)lv_event_get_user_data(e);
    int kind = packed >> 16;
    int index = packed & 0xffff;
    group_light_cmd_t cmd = { .set_power = true };
    char name[32] = "";
    if (kind == 1) {
        size_t count = 0;
        const group_preset_t *presets = group_presets(&count);
        if (index < 0 || (size_t)index >= count) return;
        const group_preset_t *preset = &presets[index];
        cmd.power = preset->power;
        cmd.set_brightness = preset->set_level;
        cmd.brightness_pct = preset->brightness_pct;
        cmd.set_cct = preset->set_level;
        cmd.cct_kelvin = preset->cct_kelvin;
        snprintf(name, sizeof(name), "%s", preset->id ? preset->id : "");
    } else if (kind == 2) {
        ui_user_scene_info_t sc;
        if (!ui_user_scene_get((size_t)index, &sc)) return;
        snprintf(name, sizeof(name), "%s", sc.name);
        cmd.power = sc.power;
        if (sc.power) {
            cmd.set_brightness = true;
            cmd.brightness_pct = sc.brightness_pct;
            if (sc.color) {
                cmd.set_hue = true;
                cmd.hue = sc.hue;
                cmd.set_saturation = true;
                cmd.saturation_pct = sc.saturation_pct;
            } else {
                cmd.set_cct = true;
                cmd.cct_kelvin = sc.cct_kelvin;
            }
        }
    } else {
        return;
    }
    bool on = group_scene_engage(kind, index, &cmd);
    if (on) sync_scene_sliders(&cmd);
    restyle_scenes();
    ESP_LOGI(TAG, "scene %s %s", name, on ? "on" : "off");
}

static void apply_levels(bool with_power_on)
{
    group_light_cmd_t cmd = {
        .set_brightness = true,
        .brightness_pct = s_bri,
    };
    if (with_power_on) {
        cmd.set_power = true;
        cmd.power = true;
    }
    if (s_color_mode) {
        cmd.set_hue = true;
        cmd.hue = s_hue;
        cmd.set_saturation = true;
        cmd.saturation_pct = s_sat;
    } else {
        cmd.set_cct = true;
        cmd.cct_kelvin = s_cct;
    }
    group_lights_apply(&cmd);
    group_scene_dismiss();
    restyle_scenes();
}

static void on_power_changed(lv_event_t *e)
{
    if (s_syncing) return;
    lv_obj_t *sw = lv_event_get_target_obj(e);
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    s_power_hold = true;
    s_power_hold_on = on;
    s_power_hold_until = esp_timer_get_time() + 4000000LL;
    group_light_cmd_t cmd = {
        .set_power = true,
        .power = on,
    };
    group_lights_apply(&cmd);
    group_scene_dismiss();
    restyle_scenes();
}

static int snap_cct(int v)
{
    int s = 2200 + ((v - 2200 + 50) / 100) * 100;
    if (s < 2200) s = 2200;
    if (s > 6500) s = 6500;
    return s;
}

static void on_bri_changed(lv_event_t *e)
{
    s_bri = (int)lv_slider_get_value(lv_event_get_target_obj(e));
    if (s_bri_val) lv_label_set_text_fmt(s_bri_val, "%d%%", s_bri);
}

static void on_bri_released(lv_event_t *e)
{
    (void)e;
    apply_levels(true);
}

static void on_cct_changed(lv_event_t *e)
{
    s_cct = snap_cct((int)lv_slider_get_value(lv_event_get_target_obj(e)));
    if (s_cct_val) lv_label_set_text_fmt(s_cct_val, "%dK", s_cct);
}

static void on_cct_released(lv_event_t *e)
{
    (void)e;
    s_color_mode = false;
    apply_levels(true);
}

static void paint_hue_label(void)
{
    if (s_hue_val && lv_obj_is_valid(s_hue_val)) {
        lv_label_set_text_fmt(s_hue_val, "%d deg  %d%%", s_hue, s_sat);
    }
}

static void place_knob(void)
{
    if (!s_pad || !s_knob || !lv_obj_is_valid(s_pad) || !lv_obj_is_valid(s_knob)) return;
    int w = lv_obj_get_width(s_pad);
    int h = lv_obj_get_height(s_pad);
    if (w < 20 || h < 20) return;
    int x = s_hue * (w - 1) / 360;
    int y = (100 - s_sat) * (h - 1) / 100;
    lv_obj_set_pos(s_knob, x - 11, y - 11);
}

static void read_pad(lv_event_t *e, bool apply)
{
    lv_indev_t *indev = lv_indev_active();
    if (!indev || !s_pad) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_area_t a;
    lv_obj_get_coords(s_pad, &a);
    int w = lv_area_get_width(&a);
    int h = lv_area_get_height(&a);
    if (w < 2 || h < 2) return;
    int x = p.x - a.x1;
    int y = p.y - a.y1;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= w) x = w - 1;
    if (y >= h) y = h - 1;
    s_hue = x * 360 / (w - 1);
    s_sat = 100 - y * 100 / (h - 1);
    if (s_hue > 360) s_hue = 360;
    if (s_sat < 0) s_sat = 0;
    paint_hue_label();
    place_knob();
    if (apply) {
        s_color_mode = true;
        apply_levels(true);
    }
    (void)e;
}

static void on_pad_press(lv_event_t *e) { read_pad(e, false); }
static void on_pad_release(lv_event_t *e) { read_pad(e, true); }
static void on_pad_size(lv_event_t *e) { (void)e; place_knob(); }

static void style_tab(lv_obj_t *btn, bool active)
{
    if (!btn) return;
    lv_obj_set_style_bg_color(btn, active ? lv_color_hex(0x2C313C) : lv_color_hex(0x161920), 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(CONTROL_THEME), 0);
    lv_obj_set_style_border_width(btn, active ? 1 : 0, 0);
    lv_obj_t *lbl = lv_obj_get_child(btn, 0);
    if (lbl) lv_obj_set_style_text_color(lbl, active ? UI_COLOR_TEXT : UI_COLOR_TEXT_DIM, 0);
}

static void show_color_mode(bool color)
{
    s_color_mode = color;
    if (s_cct_row) {
        if (color) lv_obj_add_flag(s_cct_row, LV_OBJ_FLAG_HIDDEN);
        else       lv_obj_remove_flag(s_cct_row, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_hue_row) {
        if (color) lv_obj_remove_flag(s_hue_row, LV_OBJ_FLAG_HIDDEN);
        else       lv_obj_add_flag(s_hue_row, LV_OBJ_FLAG_HIDDEN);
    }
    style_tab(s_mode_cct, !color);
    style_tab(s_mode_color, color);
    if (color) place_knob();
}

static void on_mode_cct(lv_event_t *e) { (void)e; show_color_mode(false); }
static void on_mode_color(lv_event_t *e) { (void)e; show_color_mode(true); }

static void on_data_changed(void *user_data)
{
    (void)user_data;
    if (s_reloading) {
        rmaker_data_state_t st = rmaker_data_state();
        if (st == RMAKER_DATA_STATE_READY || st == RMAKER_DATA_STATE_ERROR) {
            s_nodes_done = true;
            finish_control_reload();
        }
    }
    if (ui_welcome_is_active()) return;
    if (!s_screen || !lv_obj_is_valid(s_screen)) return;
    if (lv_screen_active() != s_screen) return;
    schedule_devices_refresh();
}

static void on_back_clicked(lv_event_t *e)
{
    (void)e;
    ui_show_home();
}

static void on_control_reload(lv_event_t *e)
{
    (void)e;
    if (s_reloading) return;
    s_reloading = true;
    s_nodes_done = false;
    s_homes_done = false;
    show_control_spin();
    rmaker_data_request_full_refresh();
    rmaker_data_request_homes_list_fetch(on_homes_fetched, NULL);
}

static void on_screen_deleted(lv_event_t *e)
{
    (void)e;
    s_epoch++;
    s_reloading = false;
    s_nodes_done = false;
    s_homes_done = false;
    if (s_refresh_timer) {
        lv_timer_delete(s_refresh_timer);
        s_refresh_timer = NULL;
    }
    hide_control_spin();
    rmaker_data_subscribe(NULL, NULL);
    if (s_homes) rmaker_home_array_free(s_homes, s_homes_count);
    s_homes = NULL;
    s_homes_count = 0;
    clear_limit();
    s_screen = NULL;
    s_body = NULL;
    s_scope = NULL;
    s_status = NULL;
    s_dev_grid = NULL;
    s_pad = NULL;
    s_knob = NULL;
    s_power = NULL;
    s_group_row = NULL;
    s_scene_row = NULL;
    s_cct_row = NULL;
    s_hue_row = NULL;
    s_cct_val = NULL;
    s_hue_val = NULL;
    s_bri_val = NULL;
    s_cct_slider = NULL;
    s_mode_cct = NULL;
    s_mode_color = NULL;
}

static lv_obj_t *section_label(lv_obj_t *parent, const char *text)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    return lbl;
}

static lv_obj_t *make_hrow(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 72);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(row, LV_DIR_HOR);
    lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
    return row;
}

static lv_obj_t *slider_block(lv_obj_t *parent, const char *name, lv_obj_t **value_out,
                              int min_v, int max_v, int value, ui_slider_kind_t kind,
                              lv_event_cb_t on_change, lv_event_cb_t on_release,
                              lv_obj_t **slider_out)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, LV_PCT(100));
    lv_obj_set_height(box, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, 6, 0);

    lv_obj_t *head = lv_obj_create(box);
    lv_obj_remove_style_all(head);
    lv_obj_set_width(head, LV_PCT(100));
    lv_obj_set_height(head, 36);
    lv_obj_t *n = lv_label_create(head);
    lv_label_set_text(n, name);
    lv_obj_set_style_text_font(n, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(n, UI_COLOR_TEXT_DIM, 0);
    lv_obj_align(n, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *v = lv_label_create(head);
    lv_obj_set_style_text_font(v, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(v, lv_color_hex(CONTROL_THEME), 0);
    lv_obj_align(v, LV_ALIGN_RIGHT_MID, 0, 0);
    *value_out = v;

    lv_obj_t *slider = lv_slider_create(box);
    lv_obj_set_width(slider, LV_PCT(100));
    lv_obj_set_height(slider, 18);
    lv_slider_set_range(slider, min_v, max_v);
    lv_slider_set_value(slider, value, LV_ANIM_OFF);
    ui_theme_style_gradient_slider(slider, kind);
    lv_obj_set_height(slider, 40);
    lv_obj_add_event_cb(slider, on_change, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(slider, on_release, LV_EVENT_RELEASED, NULL);
    *slider_out = slider;
    return box;
}

static void add_scene_pill(const char *name, const lv_font_t *font, const char *icon, int kind, int index)
{
    make_pill(s_scene_row, name, font, icon, NULL, NULL);
    lv_obj_t *btn = lv_obj_get_child(s_scene_row, (int32_t)(lv_obj_get_child_count(s_scene_row) - 1));
    int packed = (kind << 16) | (index & 0xffff);
    lv_obj_add_event_cb(btn, on_scene_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)packed);
}

static void build_scenes(lv_obj_t *parent)
{
    s_scene_row = make_hrow(parent);
    size_t count = 0;
    const group_preset_t *presets = group_presets(&count);
    s_preset_n = count;
    size_t icons = sizeof(s_scene_icons) / sizeof(s_scene_icons[0]);
    for (size_t i = 0; i < count; i++) {
        const char *icon = i < icons ? s_scene_icons[i] : ICON_HOME;
        add_scene_pill(presets[i].name, &lv_font_montserrat_24, icon, 1, (int)i);
    }
    size_t users = ui_user_scene_count();
    for (size_t i = 0; i < users; i++) {
        ui_user_scene_info_t sc;
        if (!ui_user_scene_get(i, &sc)) continue;
        add_scene_pill(sc.name, pill_font(sc.name), sc.icon ? sc.icon : ICON_HOME, 2, (int)i);
    }
    restyle_scenes();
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

static void build_color_pad(lv_obj_t *parent)
{
    s_pad = lv_obj_create(parent);
    lv_obj_remove_style_all(s_pad);
    lv_obj_set_width(s_pad, LV_PCT(100));
    lv_obj_set_height(s_pad, 128);
    lv_obj_set_style_radius(s_pad, 14, 0);
    lv_obj_set_style_clip_corner(s_pad, true, 0);
    lv_obj_set_flex_flow(s_pad, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(s_pad, 0, 0);
    lv_obj_remove_flag(s_pad, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_pad, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_pad, on_pad_press, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_pad, on_pad_release, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_pad, on_pad_size, LV_EVENT_SIZE_CHANGED, NULL);

    for (int i = 0; i < 24; i++) {
        lv_obj_t *slice = lv_obj_create(s_pad);
        lv_obj_remove_style_all(slice);
        lv_obj_set_height(slice, LV_PCT(100));
        lv_obj_set_flex_grow(slice, 1);
        lv_obj_set_style_bg_opa(slice, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(slice, lv_color_hsv_to_rgb((uint16_t)(i * 15), 100, 100), 0);
        lv_obj_set_style_bg_grad_color(slice, lv_color_white(), 0);
        lv_obj_set_style_bg_grad_dir(slice, LV_GRAD_DIR_VER, 0);
        lv_obj_remove_flag(slice, LV_OBJ_FLAG_CLICKABLE);
    }

    s_knob = lv_obj_create(s_pad);
    lv_obj_remove_style_all(s_knob);
    lv_obj_set_size(s_knob, 22, 22);
    lv_obj_set_style_radius(s_knob, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_knob, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(s_knob, lv_color_white(), 0);
    lv_obj_set_style_border_width(s_knob, 3, 0);
    lv_obj_add_flag(s_knob, LV_OBJ_FLAG_FLOATING);
    lv_obj_add_flag(s_knob, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_remove_flag(s_knob, LV_OBJ_FLAG_CLICKABLE);
}

typedef struct {
    char *node_id;
    char *device_name;
} dev_ref_t;

static void on_dev_ref_delete(lv_event_t *e)
{
    dev_ref_t *r = lv_event_get_user_data(e);
    if (!r) return;
    free(r->node_id);
    free(r->device_name);
    free(r);
}

static void open_detail_async(void *user_data)
{
    char *packed = user_data;
    if (!packed) return;
    ui_device_detail_set_back(ui_show_control);
    ui_show_device_detail(packed, packed + strlen(packed) + 1);
    free(packed);
}

static void on_device_clicked(lv_event_t *e)
{
    dev_ref_t *r = lv_event_get_user_data(e);
    if (!r || !r->node_id || !r->device_name) return;
    size_t n = strlen(r->node_id);
    size_t m = strlen(r->device_name);
    char *packed = malloc(n + m + 2);
    if (!packed) return;
    memcpy(packed, r->node_id, n + 1);
    memcpy(packed + n + 1, r->device_name, m + 1);
    lv_async_call(open_detail_async, packed);
}

static int param_pct(const rmaker_param_t *p)
{
    int v = (int)p->value.i;
    if (p->i_max > 100 && p->i_max > 0) return v * 100 / (int)p->i_max;
    return v;
}

static const rmaker_param_t *find_type(const rmaker_device_t *dev, const char *type)
{
    for (size_t i = 0; i < dev->params_count; i++) {
        const rmaker_param_t *p = &dev->params[i];
        if (p->type && strcmp(p->type, type) == 0) return p;
    }
    return NULL;
}

static void refresh_devices(void)
{
    if (!s_dev_grid || !lv_obj_is_valid(s_dev_grid)) return;
    int scroll_y = (s_body && lv_obj_is_valid(s_body)) ? lv_obj_get_scroll_y(s_body) : 0;
    lv_obj_clean(s_dev_grid);

    typedef struct {
        char *node_id;
        char *device_name;
        char *display;
        char *type;
        bool online;
        bool power;
        bool has_bri;
        bool has_cct;
        bool has_hue;
        int bri;
        int cct;
        int hue;
        int sat;
    } snap_t;

    snap_t *snaps = NULL;
    size_t nsnap = 0;
    int online = 0, on = 0, offline = 0;

    rmaker_data_lock();
    size_t count = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&count);
    for (size_t i = 0; i < count; i++) {
        const rmaker_node_t *node = &nodes[i];
        const char *self = esp_rmaker_get_node_id();
        if (self && node->id && strcmp(node->id, self) == 0) continue;
        if (!id_allowed(node->id)) continue;
        for (size_t d = 0; d < node->devices_count; d++) {
            const rmaker_device_t *dev = &node->devices[d];
            if (!device_is_light(dev) || !dev->name) continue;
            snap_t *grown = realloc(snaps, (nsnap + 1) * sizeof(*snaps));
            if (!grown) continue;
            snaps = grown;
            snap_t *s = &snaps[nsnap++];
            memset(s, 0, sizeof(*s));
            s->node_id = node->id ? strdup(node->id) : NULL;
            s->device_name = strdup(dev->name);
            s->display = strdup(dev->display_name && dev->display_name[0] ? dev->display_name : dev->name);
            s->type = dev->type ? strdup(dev->type) : NULL;
            s->online = node->online;
            const rmaker_param_t *power = find_type(dev, "esp.param.power");
            const rmaker_param_t *bri = find_type(dev, "esp.param.brightness");
            const rmaker_param_t *cct = find_type(dev, "esp.param.cct");
            const rmaker_param_t *hue = find_type(dev, "esp.param.hue");
            s->power = power && power->value.b;
            if (bri) { s->has_bri = true; s->bri = param_pct(bri); }
            if (cct) { s->has_cct = true; s->cct = (int)cct->value.i; }
            if (hue) {
                s->has_hue = true;
                int hv = (int)hue->value.i;
                s->hue = (hue->i_max > 100) ? hv : hv * 360 / 100;
                if (s->hue < 0) s->hue = 0;
                if (s->hue > 360) s->hue = 360;
                const rmaker_param_t *satp = find_type(dev, "esp.param.saturation");
                s->sat = satp ? param_pct(satp) : 100;
            }
            if (s->online) online++;
            else offline++;
            if (s->online && s->power) on++;
        }
    }
    rmaker_data_unlock();

    if (s_status && lv_obj_is_valid(s_status)) {
        if (nsnap == 0) lv_label_set_text(s_status, "No lights in this group");
        else lv_label_set_text_fmt(s_status, "%d online, %d on, %d offline", online, on, offline);
    }

    for (size_t i = 0; i < nsnap; i++) {
        snap_t *s = &snaps[i];
        lv_obj_t *card = lv_button_create(s_dev_grid);
        lv_obj_set_width(card, LV_PCT(31));
        lv_obj_set_height(card, 168);
        lv_obj_set_style_radius(card, 16, 0);
        lv_obj_set_style_shadow_width(card, 0, 0);
        lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(card, s->online && s->power ? lv_color_hex(CONTROL_THEME) : UI_COLOR_BORDER, 0);
        lv_obj_set_style_border_width(card, 1, 0);
        lv_obj_set_style_pad_all(card, 14, 0);
        if (!s->online) lv_obj_set_style_opa(card, LV_OPA_60, 0);

        const char *icon = ICON_DEV_LIGHT;
        uint32_t color = 0xFFB443;
        device_style_resolve(s->node_id, s->device_name, s->type, &icon, &color);
        lv_obj_t *glyph = lv_label_create(card);
        lv_label_set_text(glyph, icon ? icon : ICON_DEV_LIGHT);
        lv_obj_set_style_text_font(glyph, UI_ICON_FONT_M, 0);
        lv_obj_set_style_text_color(glyph, lv_color_hex(color), 0);
        lv_obj_align(glyph, LV_ALIGN_TOP_LEFT, 0, 0);

        const char *badge = !s->online ? "Offline" : (s->power ? "On" : "Off");
        lv_obj_t *tag = lv_label_create(card);
        lv_label_set_text(tag, badge);
        lv_obj_set_style_text_font(tag, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(tag, s->online && s->power ? lv_color_hex(CONTROL_THEME) : UI_COLOR_TEXT_DIM, 0);
        lv_obj_align(tag, LV_ALIGN_TOP_RIGHT, 0, 4);

        lv_obj_t *name = lv_label_create(card);
        lv_label_set_text(name, s->display && s->display[0] ? s->display : "Light");
        lv_obj_set_style_text_font(name, &ui_font_name_32, 0);
        lv_obj_set_style_text_color(name, UI_COLOR_TEXT, 0);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_set_width(name, LV_PCT(100));
        lv_obj_align(name, LV_ALIGN_BOTTOM_LEFT, 0, -32);

        char line[48];
        if (!s->online) snprintf(line, sizeof(line), "Offline");
        else if (s->has_cct && s->has_bri) snprintf(line, sizeof(line), "%dK  %d%%", s->cct, s->bri);
        else if (s->has_hue && s->has_bri) snprintf(line, sizeof(line), "%d%%", s->bri);
        else if (s->has_bri) snprintf(line, sizeof(line), "%d%%", s->bri);
        else snprintf(line, sizeof(line), s->power ? "On" : "Off");
        lv_obj_t *sub = lv_label_create(card);
        lv_label_set_text(sub, line);
        lv_obj_set_style_text_font(sub, &lv_font_montserrat_20, 0);
        lv_obj_set_width(sub, (s->online && s->has_hue && !(s->has_cct && s->has_bri)) ? LV_PCT(70) : LV_PCT(100));
        lv_obj_set_style_text_color(sub, UI_COLOR_TEXT_DIM, 0);
        if (s->online && s->has_hue && !(s->has_cct && s->has_bri)) {
            lv_obj_t *chip = ui_color_chip(card, s->hue, s->sat);
            lv_obj_align(chip, LV_ALIGN_BOTTOM_LEFT, 0, 0);
            lv_obj_align_to(sub, chip, LV_ALIGN_OUT_RIGHT_MID, 8, 0);
        } else {
            lv_obj_align(sub, LV_ALIGN_BOTTOM_LEFT, 0, 0);
        }

        dev_ref_t *ref = calloc(1, sizeof(*ref));
        if (ref) {
            ref->node_id = s->node_id ? strdup(s->node_id) : NULL;
            ref->device_name = s->device_name ? strdup(s->device_name) : NULL;
            lv_obj_add_event_cb(card, on_device_clicked, LV_EVENT_CLICKED, ref);
            lv_obj_add_event_cb(card, on_dev_ref_delete, LV_EVENT_DELETE, ref);
        }
        free(s->node_id);
        free(s->device_name);
        free(s->display);
        free(s->type);
    }
    free(snaps);
    if (s_body && lv_obj_is_valid(s_body)) lv_obj_scroll_to_y(s_body, scroll_y, LV_ANIM_OFF);
}

void ui_show_control(void)
{
    ui_set_settings_back(ui_show_control);
    bsp_display_lock(0);
    s_epoch++;

    s_screen = lv_obj_create(NULL);
    ui_theme_apply_root(s_screen);
    ui_theme_add_accent_strip(s_screen, lv_color_hex(CONTROL_THEME));
    lv_obj_add_event_cb(s_screen, on_screen_deleted, LV_EVENT_DELETE, NULL);

    ui_status_bar_create(s_screen, "Home  >  Control");

    lv_obj_t *back = ui_theme_make_back_btn(s_screen, on_back_clicked);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 0, 80);

    lv_obj_t *reload = lv_button_create(s_screen);
    ui_theme_style_back_btn(reload);
    lv_obj_align(reload, LV_ALIGN_TOP_RIGHT, 0, 80);
    lv_obj_add_event_cb(reload, on_control_reload, LV_EVENT_CLICKED, NULL);
    lv_obj_t *reload_lbl = lv_label_create(reload);
    lv_label_set_text(reload_lbl, "Reload");
    lv_obj_center(reload_lbl);

    s_scope = lv_label_create(s_screen);
    lv_label_set_text(s_scope, "All devices");
    lv_obj_set_style_text_font(s_scope, &ui_font_name_32, 0);
    lv_obj_set_style_text_color(s_scope, UI_COLOR_TEXT, 0);
    lv_obj_set_width(s_scope, 560);
    lv_label_set_long_mode(s_scope, LV_LABEL_LONG_DOT);
    lv_obj_align_to(s_scope, back, LV_ALIGN_OUT_RIGHT_MID, 24, 0);

    s_status = lv_label_create(s_screen);
    lv_label_set_text(s_status, "No lights in this group");
    lv_obj_set_style_text_font(s_status, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_status, lv_color_hex(CONTROL_THEME), 0);
    lv_obj_align(s_status, LV_ALIGN_TOP_LEFT, 200, 148);

    s_power = lv_switch_create(s_screen);
    lv_obj_set_size(s_power, 84, 46);
    lv_obj_align_to(s_power, reload, LV_ALIGN_OUT_LEFT_MID, -16, 0);
    lv_obj_set_style_bg_color(s_power, lv_color_hex(0x34C759), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_event_cb(s_power, on_power_changed, LV_EVENT_VALUE_CHANGED, NULL);

    s_body = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_body);
    lv_obj_set_size(s_body, LV_PCT(100), 460);
    lv_obj_align(s_body, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_flex_flow(s_body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(s_body, 8, 0);
    lv_obj_set_scrollbar_mode(s_body, LV_SCROLLBAR_MODE_OFF);

    s_group_row = make_hrow(s_body);

    section_label(s_body, "Scenes");
    build_scenes(s_body);

    section_label(s_body, "Lighting");
    lv_obj_t *card = lv_obj_create(s_body);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_border_color(card, UI_COLOR_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_pad_all(card, 16, 0);
    lv_obj_set_style_pad_row(card, 12, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *modes = make_hrow(card);
    lv_obj_set_height(modes, 60);
    s_mode_cct = make_tab(modes, "CCT", on_mode_cct);
    s_mode_color = make_tab(modes, "Color", on_mode_color);

    s_cct_row = slider_block(card, "Color temperature", &s_cct_val, 2200, 6500, s_cct,
                             UI_SLIDER_KIND_CCT, on_cct_changed, on_cct_released, &s_cct_slider);
    lv_label_set_text_fmt(s_cct_val, "%dK", s_cct);

    s_hue_row = lv_obj_create(card);
    lv_obj_remove_style_all(s_hue_row);
    lv_obj_set_width(s_hue_row, LV_PCT(100));
    lv_obj_set_height(s_hue_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_hue_row, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_hue_row, 8, 0);
    lv_obj_t *hue_head = lv_obj_create(s_hue_row);
    lv_obj_remove_style_all(hue_head);
    lv_obj_set_width(hue_head, LV_PCT(100));
    lv_obj_set_height(hue_head, 36);
    lv_obj_t *hue_name = lv_label_create(hue_head);
    lv_label_set_text(hue_name, "Hue / Saturation");
    lv_obj_set_style_text_font(hue_name, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(hue_name, UI_COLOR_TEXT_DIM, 0);
    lv_obj_align(hue_name, LV_ALIGN_LEFT_MID, 0, 0);
    s_hue_val = lv_label_create(hue_head);
    lv_obj_set_style_text_font(s_hue_val, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_hue_val, lv_color_hex(CONTROL_THEME), 0);
    lv_obj_align(s_hue_val, LV_ALIGN_RIGHT_MID, 0, 0);
    paint_hue_label();
    build_color_pad(s_hue_row);

    lv_obj_t *bri_slider = NULL;
    slider_block(card, "Brightness", &s_bri_val, 0, 100, s_bri,
                 UI_SLIDER_KIND_BRIGHTNESS, on_bri_changed, on_bri_released, &bri_slider);
    lv_label_set_text_fmt(s_bri_val, "%d%%", s_bri);

    lv_obj_t *hint = lv_label_create(card);
    lv_label_set_text(hint, "Applies to every light in this group.");
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(hint, UI_COLOR_TEXT_DIM, 0);

    section_label(s_body, "Devices");
    s_dev_grid = lv_obj_create(s_body);
    lv_obj_remove_style_all(s_dev_grid);
    lv_obj_set_width(s_dev_grid, LV_PCT(100));
    lv_obj_set_height(s_dev_grid, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_dev_grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(s_dev_grid, 12, 0);
    lv_obj_set_style_pad_row(s_dev_grid, 12, 0);
    lv_obj_remove_flag(s_dev_grid, LV_OBJ_FLAG_SCROLLABLE);

    show_color_mode(false);
    rmaker_data_subscribe(on_data_changed, NULL);
    if (!adopt_cached_homes()) {
        select_group(0, -1, -1, false);
        sync_power_switch();
    }

    ui_nav_load(s_screen);
    bsp_display_unlock();
}
