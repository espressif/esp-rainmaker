#include "ui.h"
#include "ui_nav.h"
#include "ui_prefetch.h"
#include "screen_welcome.h"
#include "theme.h"
#include "icons.h"
#include "device_style.h"
#include "status_bar.h"
#include "tile_size.h"
#include "rmaker_data.h"
#include "app_node_ctrl.h"
#include "rmaker_group_model.h"
#include "group_params.h"
#include "esp_log.h"
#include "esp_rmaker_core.h"
#include "bsp/m5stack_tab5.h"
#include "nvs.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static const char *TAG = "ui_devices";

static bool node_is_self(const char *node_id)
{
    const char *self = esp_rmaker_get_node_id();
    return self && node_id && strcmp(node_id, self) == 0;
}

LV_FONT_DECLARE(ui_font_name_32);

/* Tile geometry resolved at ui_show_devices() entry from the persisted
 * tile_size preset (Small / Medium / Large). cols × rows tiles per page;
 * whole-page paginated nav avoids the scroll-resets-on-refresh problem
 * and keeps interaction predictable. */
static tile_geom_t s_geom;
#define TILES_PER_PAGE  (s_geom.tiles_per_page)

static lv_obj_t *s_screen      = NULL;
static lv_obj_t *s_grid        = NULL;
static lv_obj_t *s_placeholder = NULL;
static lv_obj_t *s_btn_prev    = NULL;
static lv_obj_t *s_btn_next    = NULL;
static lv_obj_t *s_lbl_page    = NULL;
/* Room tab strip — visible only in HOME scope. Owns the heap room IDs
 * (used to repaint the strip and to set the in-room filter). The title
 * pointer is held so we can hide the static "Devices" label when the
 * tab strip takes over the upper row in HOME scope. The chevrons
 * appear at the strip's edges only when there are hidden tabs in that
 * direction — visual cue that the strip is scrollable. */
static lv_obj_t *s_tabs_row       = NULL;
static lv_obj_t *s_tabs_chev_l    = NULL;
static lv_obj_t *s_tabs_chev_r    = NULL;
static lv_obj_t *s_title          = NULL;
static lv_obj_t *s_subtitle       = NULL;
static lv_obj_t *s_back           = NULL;
static char     *s_active_room_id = NULL;   /* NULL = "All" pseudo-tab */
static bool      s_row_sync;
static rmaker_home_t *s_homes = NULL;
static size_t         s_homes_count = 0;
static uint32_t       s_epoch = 0;
static lv_obj_t      *s_spin_box = NULL;
static bool           s_reloading = false;
static bool           s_nodes_done = false;
static bool           s_homes_done = false;
static const char *NVS_NS_DEV   = "ui";
static const char *NVS_KEY_DEV_ROOM = "dev_room";

/* Forward decls — the room-tab click handler resnaps + redraws via
 * functions defined later in the file. */
static void snapshot_from_cache(void);
static void render_current_page(void);
static void show_spinner(void);

// Flat snapshot of (node, device) pairs taken from the cache. Re-built on
// screen open, on Reload tap, and on every cache notify so the visible
// page reflects the latest known state. Page index `s_page` is preserved
// across rebuilds so the user doesn't get yanked back to page 1 on every
// optimistic toggle.
//
// device_name is the API-side identifier (config.devices[].name) and is
// used as the device key in set_node_params. display_name is what the
// user has renamed the device to via the phone app — runtime "Name" param
// (esp.param.name) — falling back to device_name when not set.
typedef struct {
    char *node_id;
    char *device_name;
    char *display_name;
    char *device_type;
    char *param_name;     // primary bool param name; NULL if device has none
    char *primary_text;   // formatted current value of primary param of any
                          //  dtype (e.g. "23.4°C", "47%"). Used by paint_tile
                          //  when the primary isn't a writable bool.
    char *room_name;
    char *status_line;
    bool  online;
    bool  on;
    bool  writable;
    bool  is_self;        // this is the controller itself (matches our node_id)
    bool  has_color;
    int   hue;
    int   sat;
} dev_view_t;

static dev_view_t *s_devs        = NULL;
static size_t      s_devs_count  = 0;
static size_t      s_page        = 0;
// Set by Reload tap, cleared once the refresh lands. Forces a
// re-snapshot even when device count is unchanged (e.g. user renamed
// a device — count stays the same but the names did change).
static bool        s_force_resnapshot = false;

/* Map known param types to a unit suffix for the tile state line.
 * Returns "" if the type is unknown. */
static const char *unit_for_param_type(const char *type)
{
    if (!type) return "";
    if (strcmp(type, "esp.param.temperature") == 0) return "\xC2\xB0""C"; /* °C */
    if (strcmp(type, "esp.param.humidity")    == 0 ||
        strcmp(type, "esp.param.brightness")  == 0 ||
        strcmp(type, "esp.param.saturation")  == 0 ||
        strcmp(type, "esp.param.intensity")   == 0) return "%";
    if (strcmp(type, "esp.param.cct")         == 0) return "K";
    if (strcmp(type, "esp.param.hue")         == 0) return "\xC2\xB0";   /* ° */
    return "";
}

/* Format a parameter's current value into a short user-visible string.
 * Output is heap-allocated; caller frees. Returns NULL for unknown
 * dtypes or when the value is empty. */
static char *format_param_value(const rmaker_param_t *par)
{
    if (!par) return NULL;
    const char *unit = unit_for_param_type(par->type);
    char buf[48];
    switch (par->dtype) {
    case RMAKER_PARAM_BOOL:
        /* Bool primaries get the existing ON/OFF rendering in paint_tile;
         * skip here so we don't double up. */
        return NULL;
    case RMAKER_PARAM_INT:
        snprintf(buf, sizeof(buf), "%ld%s", (long)par->value.i, unit);
        return strdup(buf);
    case RMAKER_PARAM_FLOAT:
        /* One decimal — temperature/humidity rarely need more on a tile. */
        snprintf(buf, sizeof(buf), "%.1f%s", par->value.f, unit);
        return strdup(buf);
    case RMAKER_PARAM_STRING:
        if (par->value.s && par->value.s[0]) return strdup(par->value.s);
        return NULL;
    default:
        return NULL;
    }
}

// Per-tile context — the bits the click + paint paths need without going
// back to the cache. Freed on LV_EVENT_DELETE.
typedef struct {
    char *node_id;
    char *device_name;
    char *display_name;
    char *device_type;
    char *param_name;
    char *primary_text;
    char *room_name;
    char *status_line;
    bool  online;
    bool  on;
    bool  writable;
    bool  is_self;
    bool  has_color;
    int   hue;
    int   sat;
} tile_ctx_t;

static void tile_ctx_free(tile_ctx_t *c)
{
    if (!c) return;
    free(c->node_id);
    free(c->device_name);
    free(c->display_name);
    free(c->device_type);
    free(c->param_name);
    free(c->primary_text);
    free(c->room_name);
    free(c->status_line);
    free(c);
}

static bool text_has_cjk(const char *s);

/* Largest face that keeps the name on one line. A wrapped 32 px name
 * climbs into the icon on a medium tile ("Temperature Sensor"). */
static const lv_font_t *fit_name_font(const char *text, int32_t max_w)
{
    if (text_has_cjk(text)) {
        return &ui_font_name_32;
    }
    const lv_font_t *fonts[] = {
        &lv_font_montserrat_32,
        &lv_font_montserrat_24,
        &lv_font_montserrat_20,
        &lv_font_montserrat_16,
        &lv_font_montserrat_14,
    };
    const lv_font_t *chosen = fonts[0];
    for (size_t i = 0; i < sizeof(fonts) / sizeof(fonts[0]); i++) {
        lv_point_t sz;
        chosen = fonts[i];
        lv_text_get_size(&sz, text ? text : "", fonts[i], 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (sz.x <= max_w) {
            break;
        }
    }
    return chosen;
}

static bool text_has_cjk(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    if (!p) return false;
    while (*p) {
        if (*p >= 0x80) return true;
        p++;
    }
    return false;
}

static const char *friendly_type(const char *type)
{
    if (!type) return "Device";
    if (strstr(type, "light")) return "Light";
    if (strstr(type, "switch")) return "Switch";
    if (strstr(type, "fan")) return "Fan";
    if (strstr(type, "sensor") || strstr(type, "temperature")) return "Sensor";
    return "Device";
}

static bool text_mentions_sensor(const char *s)
{
    if (!s) return false;
    return strcasestr(s, "sensor") || strcasestr(s, "temperature");
}

static bool is_sensor_names(const char *type, const char *name, const char *display)
{
    return text_mentions_sensor(type) || text_mentions_sensor(name) ||
           text_mentions_sensor(display);
}

static const rmaker_param_t *find_temperature(const rmaker_device_t *dev)
{
    const rmaker_param_t *named = NULL;
    if (!dev) return NULL;
    for (size_t p = 0; p < dev->params_count; p++) {
        const rmaker_param_t *par = &dev->params[p];
        if (par->type && strcmp(par->type, "esp.param.temperature") == 0) return par;
        if (!named && par->name && strcasestr(par->name, "temperature")) named = par;
    }
    return named;
}

/* Whole degrees when the value is integral, otherwise one decimal. */
static char *format_reading(const rmaker_param_t *par)
{
    char buf[16];
    if (!par) return NULL;
    if (par->dtype == RMAKER_PARAM_INT) {
        snprintf(buf, sizeof(buf), "%ld", (long)par->value.i);
        return strdup(buf);
    }
    if (par->dtype == RMAKER_PARAM_FLOAT) {
        float v = par->value.f;
        if (v == (float)(int)v) snprintf(buf, sizeof(buf), "%d", (int)v);
        else snprintf(buf, sizeof(buf), "%.1f", v);
        return strdup(buf);
    }
    return NULL;
}

/* Vertical stem plus a round bulb, same mark as the provision list. */
static lv_obj_t *make_sensor_mark(lv_obj_t *parent, uint32_t color)
{
    lv_color_t c = lv_color_hex(color);
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, 28, 36);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *stem = lv_obj_create(box);
    lv_obj_remove_style_all(stem);
    lv_obj_set_size(stem, 8, 22);
    lv_obj_align(stem, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(stem, c, 0);
    lv_obj_set_style_bg_opa(stem, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(stem, 4, 0);
    lv_obj_remove_flag(stem, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *bulb = lv_obj_create(box);
    lv_obj_remove_style_all(bulb);
    lv_obj_set_size(bulb, 16, 16);
    lv_obj_align(bulb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(bulb, c, 0);
    lv_obj_set_style_bg_opa(bulb, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(bulb, LV_RADIUS_CIRCLE, 0);
    lv_obj_remove_flag(bulb, LV_OBJ_FLAG_CLICKABLE);
    return box;
}

static void on_row_clicked(lv_event_t *e);
static void on_switch_changed(lv_event_t *e);
static void open_detail_async(void *user_data);

/* Re-paints one device card. Caller does NOT need the cache lock.
 * Layout matches a scene tile: icon top-left, control top-right, name
 * along the bottom. Colours stay the Devices palette. */
static void paint_tile(lv_obj_t *card, const tile_ctx_t *c)
{
    const char *icon = ICON_DEV_LIGHT;
    uint32_t raw = 0xFFB443;
    device_style_resolve(c->node_id, c->device_name, c->device_type, &icon, &raw);
    bool lit = c->online && c->on;
    bool sensor = is_sensor_names(c->device_type, c->device_name, c->display_name);

    lv_obj_clean(card);
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x4FC3F7), 0);
    lv_obj_set_style_border_width(card, lit ? 3 : 1, 0);
    lv_obj_set_style_pad_all(card, 16, 0);
    lv_obj_set_style_opa(card, c->online ? LV_OPA_COVER : LV_OPA_50, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    int32_t av = (s_geom.tile_h > 0 && s_geom.tile_h < 160) ? 40 : 52;
    lv_obj_t *avatar = lv_obj_create(card);
    lv_obj_remove_style_all(avatar);
    lv_obj_set_size(avatar, av, av);
    lv_obj_set_style_radius(avatar, 14, 0);
    lv_obj_set_style_bg_color(avatar, UI_COLOR_SURFACE_HI, 0);
    lv_obj_set_style_bg_opa(avatar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(avatar, 0, 0);
    lv_obj_remove_flag(avatar, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(avatar, LV_ALIGN_TOP_LEFT, 0, 0);
    device_style_t ovr = device_style_get(c->node_id, c->device_name);
    if (sensor && ovr.icon_idx == DEVICE_STYLE_AUTO) {
        lv_obj_t *mark = make_sensor_mark(avatar, 0x4FC3F7);
        lv_obj_center(mark);
    } else {
        lv_obj_t *glyph = lv_label_create(avatar);
        lv_label_set_text(glyph, icon ? icon : ICON_DEV_LIGHT);
        lv_obj_set_style_text_font(glyph, UI_ICON_FONT_M, 0);
        lv_obj_set_style_text_color(glyph, lv_color_hex(raw), 0);
        lv_obj_center(glyph);
    }

    if (sensor) {
        char num[12];
        char temp[32];
        if (c->online && c->primary_text && c->primary_text[0]) {
            size_t n = strlen(c->primary_text);
            if (n >= sizeof(num)) n = sizeof(num) - 1;
            memcpy(num, c->primary_text, n);
            num[n] = '\0';
        } else {
            memcpy(num, "--", 3);
        }
        snprintf(temp, sizeof(temp), "%s\xC2\xB0""C", num);
        lv_obj_t *reading = lv_label_create(card);
        lv_label_set_text(reading, temp);
        lv_obj_set_style_text_font(reading, &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_color(reading, UI_COLOR_TEXT, 0);
        lv_obj_align(reading, LV_ALIGN_TOP_RIGHT, 0, 8);
        lv_obj_remove_flag(reading, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_t *sw = lv_switch_create(card);
        lv_obj_set_size(sw, 64, 36);
        lv_obj_set_style_bg_color(sw, lv_color_hex(0x34C759), LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_align(sw, LV_ALIGN_TOP_RIGHT, 0, 4);
        s_row_sync = true;
        if (lit) lv_obj_add_state(sw, LV_STATE_CHECKED);
        else     lv_obj_remove_state(sw, LV_STATE_CHECKED);
        s_row_sync = false;
        if (!c->online || !c->writable || !c->param_name) {
            lv_obj_add_state(sw, LV_STATE_DISABLED);
        }
        lv_obj_add_event_cb(sw, on_switch_changed, LV_EVENT_VALUE_CHANGED, (void *)c);
    }

    const char *shown = (c->display_name && c->display_name[0]) ? c->display_name
                        : (c->device_name ? c->device_name : "Device");
    const char *room = (c->room_name && c->room_name[0]) ? c->room_name : NULL;
    char sub[96];
    if (!c->online) {
        snprintf(sub, sizeof(sub), "Offline");
    } else if (sensor) {
        snprintf(sub, sizeof(sub), "%s", room ? room : friendly_type(c->device_type));
    } else if (c->status_line && c->status_line[0]) {
        snprintf(sub, sizeof(sub), "%s", c->status_line);
    } else if (room) {
        snprintf(sub, sizeof(sub), "%s", room);
    } else {
        snprintf(sub, sizeof(sub), "%s", friendly_type(c->device_type));
    }

    lv_obj_t *sub_lbl = lv_label_create(card);
    lv_label_set_text(sub_lbl, sub);
    lv_obj_set_width(sub_lbl, (c->online && c->has_color && !sensor) ? LV_PCT(78) : LV_PCT(100));
    lv_label_set_long_mode(sub_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(sub_lbl, text_has_cjk(sub) ? &ui_font_name_32 : &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(sub_lbl, c->online ? UI_COLOR_TEXT_DIM : lv_color_hex(0xFF6961), 0);
    lv_obj_remove_flag(sub_lbl, LV_OBJ_FLAG_CLICKABLE);
    if (c->online && c->has_color && !sensor) {
        lv_obj_t *chip = ui_color_chip(card, c->hue, c->sat);
        lv_obj_align(chip, LV_ALIGN_BOTTOM_LEFT, 0, 0);
        lv_obj_align_to(sub_lbl, chip, LV_ALIGN_OUT_RIGHT_MID, 8, 0);
    } else {
        lv_obj_align(sub_lbl, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    }

    int32_t name_w = (s_geom.tile_w > 48 ? s_geom.tile_w : 280) - 32;
    const lv_font_t *name_font = fit_name_font(shown, name_w);
    lv_obj_t *name = lv_label_create(card);
    lv_label_set_text(name, shown);
    lv_obj_set_width(name, name_w);
    lv_obj_set_height(name, lv_font_get_line_height(name_font));
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(name, name_font, 0);
    lv_obj_set_style_text_color(name, UI_COLOR_TEXT, 0);
    lv_obj_align(name, LV_ALIGN_BOTTOM_LEFT, 0, -46);
    lv_obj_remove_flag(name, LV_OBJ_FLAG_CLICKABLE);
}

static void clear_devs(void)
{
    for (size_t i = 0; i < s_devs_count; i++) {
        free(s_devs[i].node_id);
        free(s_devs[i].device_name);
        free(s_devs[i].display_name);
        free(s_devs[i].device_type);
        free(s_devs[i].param_name);
        free(s_devs[i].primary_text);
        free(s_devs[i].room_name);
        free(s_devs[i].status_line);
    }
    free(s_devs);
    s_devs       = NULL;
    s_devs_count = 0;
}

/* Publish the nodes on this page as the group scene presets act on. */
static void publish_visible_group(void)
{
    const char **ids = NULL;
    size_t n = 0;
    if (s_devs_count > 0) {
        ids = calloc(s_devs_count, sizeof(*ids));
        if (ids) {
            for (size_t i = 0; i < s_devs_count; i++) {
                if (s_devs[i].node_id) ids[n++] = s_devs[i].node_id;
            }
        }
    }
    group_control_set_filter(ids, n);
    free(ids);
}

// Snapshot the cache into our flat view list, copying the strings we
// care about so we can drop the cache lock immediately.
/* All (s_active_room_id == NULL) matches every node in the account-wide
 * cache. A room matches its own node ids. A group that has no child
 * rooms matches the group's own node ids. */
static bool active_choice(const char **name_out, char ***ids_out, size_t *count_out)
{
    if (name_out) *name_out = NULL;
    if (ids_out) *ids_out = NULL;
    if (count_out) *count_out = 0;
    if (!s_active_room_id) return false;
    for (size_t h = 0; h < s_homes_count; h++) {
        for (size_t r = 0; r < s_homes[h].rooms_count; r++) {
            rmaker_room_t *room = &s_homes[h].rooms[r];
            if (!room->id || strcmp(room->id, s_active_room_id) != 0) continue;
            if (name_out) *name_out = room->name;
            if (ids_out) *ids_out = room->node_ids;
            if (count_out) *count_out = room->node_ids_count;
            return true;
        }
        if (!s_homes[h].is_home && s_homes[h].rooms_count == 0 && s_homes[h].id &&
            strcmp(s_homes[h].id, s_active_room_id) == 0) {
            if (name_out) *name_out = s_homes[h].name;
            if (ids_out) *ids_out = s_homes[h].node_ids;
            if (count_out) *count_out = s_homes[h].node_ids_count;
            return true;
        }
    }
    return false;
}

static bool node_in_active_room(const char *node_id)
{
    if (!s_active_room_id) return true;
    char **ids = NULL;
    size_t n = 0;
    if (!active_choice(NULL, &ids, &n) || !node_id) return false;
    for (size_t i = 0; i < n; i++) {
        if (ids[i] && strcmp(ids[i], node_id) == 0) return true;
    }
    return false;
}

static const rmaker_param_t *param_by_type(const rmaker_device_t *dev, const char *type)
{
    if (!dev || !type) return NULL;
    for (size_t i = 0; i < dev->params_count; i++) {
        const rmaker_param_t *p = &dev->params[i];
        if (p->type && strcmp(p->type, type) == 0) return p;
    }
    return NULL;
}

static int param_pct(const rmaker_param_t *p)
{
    int v = (int)p->value.i;
    if (p->i_max > 100 && p->i_max > 0) return v * 100 / (int)p->i_max;
    return v;
}

/* Caller holds rmaker_data_lock. */
static char *make_status_line(const rmaker_device_t *dev, bool online, bool on)
{
    char buf[72];
    const rmaker_param_t *bri = param_by_type(dev, "esp.param.brightness");
    const rmaker_param_t *cct = param_by_type(dev, "esp.param.cct");
    const rmaker_param_t *hue = param_by_type(dev, "esp.param.hue");
    const rmaker_param_t *sat = param_by_type(dev, "esp.param.saturation");
    if (!online) snprintf(buf, sizeof(buf), "Offline");
    else if (cct && bri) snprintf(buf, sizeof(buf), "%ldK  %d%%", (long)cct->value.i, param_pct(bri));
    else if (hue && bri) snprintf(buf, sizeof(buf), "%d%%", param_pct(bri));
    else if (bri) snprintf(buf, sizeof(buf), "%d%%", param_pct(bri));
    else if (on) snprintf(buf, sizeof(buf), "On");
    else snprintf(buf, sizeof(buf), "Off");
    (void)sat;
    return strdup(buf);
}

/* Hue lights get a colour chip. CCT lights keep the kelvin text. */
static void read_light_color(const rmaker_device_t *dev, bool *has, int *hue, int *sat)
{
    *has = false;
    *hue = 0;
    *sat = 100;
    if (!dev) return;
    const rmaker_param_t *cct = param_by_type(dev, "esp.param.cct");
    const rmaker_param_t *bri = param_by_type(dev, "esp.param.brightness");
    const rmaker_param_t *h = param_by_type(dev, "esp.param.hue");
    if (!h || (cct && bri)) return;
    *has = true;
    int hv = (int)h->value.i;
    *hue = (h->i_max > 100) ? hv : hv * 360 / 100;
    if (*hue < 0) *hue = 0;
    if (*hue > 360) *hue = 360;
    const rmaker_param_t *s = param_by_type(dev, "esp.param.saturation");
    if (s) *sat = param_pct(s);
}

static char *room_name_for_node(const char *node_id)
{
    if (!node_id) return NULL;
    for (size_t h = 0; h < s_homes_count; h++) {
        for (size_t i = 0; i < s_homes[h].rooms_count; i++) {
            const rmaker_room_t *r = &s_homes[h].rooms[i];
            for (size_t n = 0; n < r->node_ids_count; n++) {
                if (r->node_ids[n] && strcmp(r->node_ids[n], node_id) == 0 &&
                    r->name && r->name[0]) {
                    return strdup(r->name);
                }
            }
        }
    }
    return NULL;
}

static void snapshot_from_cache(void)
{
    clear_devs();

    rmaker_data_lock();
    size_t                count = 0;
    const rmaker_node_t  *nodes = rmaker_data_nodes(&count);

    size_t total = 0;
    for (size_t i = 0; i < count; i++) {
        if (node_is_self(nodes[i].id)) continue;
        if (!node_in_active_room(nodes[i].id)) continue;
        total += nodes[i].devices_count;
    }
    if (total == 0) {
        rmaker_data_unlock();
        publish_visible_group();
        return;
    }

    s_devs = calloc(total, sizeof(dev_view_t));
    if (!s_devs) {
        rmaker_data_unlock();
        publish_visible_group();
        return;
    }

    for (size_t i = 0; i < count; i++) {
        const rmaker_node_t *n = &nodes[i];
        if (node_is_self(n->id)) continue;
        if (!node_in_active_room(n->id)) continue;
        for (size_t d = 0; d < n->devices_count; d++) {
            const rmaker_device_t *dev = &n->devices[d];
            dev_view_t *v = &s_devs[s_devs_count];
            v->node_id     = strdup(n->id);
            v->device_name = strdup(dev->name);
            v->device_type = dev->type ? strdup(dev->type) : NULL;
            v->online      = n->online;
            v->is_self     = false;

            v->display_name = strdup(dev->display_name ? dev->display_name : dev->name);

            // Walk the params once, capturing two things from the primary:
            //   - bool toggle context (param_name/writable/on) for tap-to-toggle
            //   - formatted current value as a string for the tile state line
            //     (used when the primary isn't a writable bool — e.g.
            //      Temperature, Humidity, mode strings, etc.)
            for (size_t p = 0; p < dev->params_count; p++) {
                const rmaker_param_t *par = &dev->params[p];
                if (!dev->primary_param ||
                    strcmp(par->name, dev->primary_param) != 0) {
                    continue;
                }
                if (par->dtype == RMAKER_PARAM_BOOL) {
                    v->param_name = strdup(par->name);
                    v->writable   = par->writable;
                    v->on         = par->value.b;
                } else {
                    v->primary_text = format_param_value(par);
                }
                break;
            }
            v->room_name = room_name_for_node(n->id);
            if (is_sensor_names(dev->type, dev->name, dev->display_name)) {
                free(v->param_name);
                v->param_name = NULL;
                v->writable = false;
                free(v->primary_text);
                v->primary_text = format_reading(find_temperature(dev));
                v->status_line = strdup(v->online ? "" : "Offline");
            } else {
                v->status_line = make_status_line(dev, v->online, v->on);
                read_light_color(dev, &v->has_color, &v->hue, &v->sat);
            }
            s_devs_count++;
        }
    }
    rmaker_data_unlock();
    publish_visible_group();
}

static size_t total_pages(void)
{
    return s_devs_count == 0 ? 1
                             : (s_devs_count + TILES_PER_PAGE - 1) / TILES_PER_PAGE;
}

static void on_tile_deleted(lv_event_t *e)
{
    tile_ctx_free((tile_ctx_t *)lv_event_get_user_data(e));
}

static void on_switch_changed(lv_event_t *e)
{
    if (s_row_sync) return;
    tile_ctx_t *c = (tile_ctx_t *)lv_event_get_user_data(e);
    if (!c || !c->online || !c->writable || !c->param_name) return;
    lv_obj_t *sw = lv_event_get_target_obj(e);
    bool new_on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    c->on = new_on;
    for (size_t i = 0; i < s_devs_count; i++) {
        if (s_devs[i].node_id && c->node_id && strcmp(s_devs[i].node_id, c->node_id) == 0 &&
            s_devs[i].device_name && c->device_name &&
            strcmp(s_devs[i].device_name, c->device_name) == 0) {
            s_devs[i].on = new_on;
            break;
        }
    }
    lv_obj_t *row = lv_obj_get_parent(sw);
    if (row) {
        lv_obj_set_style_border_color(row, lv_color_hex(0x4FC3F7), 0);
        lv_obj_set_style_border_width(row, new_on ? 3 : 1, 0);
    }
    ESP_LOGI(TAG, "%s -> %s", c->device_name, new_on ? "ON" : "OFF");
    rmaker_data_set_param(c->node_id, c->device_name, c->param_name,
                          new_on ? "true" : "false");
}

static void on_row_clicked(lv_event_t *e)
{
    /* The power switch is a child. Its click must not open the detail page. */
    if (lv_event_get_target(e) != lv_event_get_current_target(e)) return;
    tile_ctx_t *c = (tile_ctx_t *)lv_event_get_user_data(e);
    if (!c || !c->node_id || !c->device_name) return;
    size_t na = strlen(c->node_id) + 1;
    size_t da = strlen(c->device_name) + 1;
    char *packed = malloc(na + da);
    if (!packed) return;
    memcpy(packed, c->node_id, na);
    memcpy(packed + na, c->device_name, da);
    lv_async_call(open_detail_async, packed);
}

// LV_EVENT_LONG_PRESSED handler runs inside the indev's processing loop;
// destroying the tile mid-handler (which lv_screen_load_anim would do)
// upsets the indev. Defer the screen change via lv_async_call. We pack
// node_id + device_name into a single malloc so the deferred callback
// doesn't depend on the tile_ctx that's about to be freed.
static void open_detail_async(void *user_data)
{
    char *packed = (char *)user_data;
    const char *node_id = packed;
    const char *device_name = packed + strlen(packed) + 1;
    ui_device_detail_set_back(ui_show_devices);
    ui_show_device_detail(node_id, device_name);
    free(packed);
}

static void update_subtitle(void)
{
    if (!s_subtitle || !lv_obj_is_valid(s_subtitle)) return;
    char name[64] = "All devices";
    const char *choice = NULL;
    active_choice(&choice, NULL, NULL);
    if (choice && choice[0]) snprintf(name, sizeof(name), "%s", choice);
    if (s_title && lv_obj_is_valid(s_title)) {
        lv_obj_set_style_text_font(s_title,
            text_has_cjk(name) ? &ui_font_name_32 : &lv_font_montserrat_32, 0);
        lv_label_set_text(s_title, name);
    }
    lv_obj_set_style_text_font(s_subtitle, &lv_font_montserrat_20, 0);
    lv_label_set_text_fmt(s_subtitle, "%u devices", (unsigned)s_devs_count);
}

static void update_nav(void)
{
    update_subtitle();
    /* The list scrolls, so the page arrows stay hidden. */
    size_t pages = total_pages();
    bool   show  = false;
    (void)pages;

    if (s_btn_prev) (show ? lv_obj_remove_flag : lv_obj_add_flag)(s_btn_prev, LV_OBJ_FLAG_HIDDEN);
    if (s_btn_next) (show ? lv_obj_remove_flag : lv_obj_add_flag)(s_btn_next, LV_OBJ_FLAG_HIDDEN);
    if (s_lbl_page) (show ? lv_obj_remove_flag : lv_obj_add_flag)(s_lbl_page, LV_OBJ_FLAG_HIDDEN);

    if (!show) return;

    char buf[24];
    snprintf(buf, sizeof(buf), "%u / %u",
             (unsigned)(s_page + 1), (unsigned)pages);
    if (s_lbl_page) lv_label_set_text(s_lbl_page, buf);

    /* Boundary pages: hide the inapplicable arrow. */
    if (s_btn_prev && s_page == 0)            lv_obj_add_flag(s_btn_prev, LV_OBJ_FLAG_HIDDEN);
    if (s_btn_next && s_page + 1 >= pages)    lv_obj_add_flag(s_btn_next, LV_OBJ_FLAG_HIDDEN);
}

/* ---- Room tabs (HOME scope only) -------------------------------------- */

static void load_active_room_from_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_DEV, NVS_READONLY, &h) != ESP_OK) return;
    size_t sz = 0;
    if (nvs_get_str(h, NVS_KEY_DEV_ROOM, NULL, &sz) == ESP_OK && sz > 0) {
        free(s_active_room_id);
        s_active_room_id = malloc(sz);
        if (s_active_room_id) nvs_get_str(h, NVS_KEY_DEV_ROOM, s_active_room_id, &sz);
        if (s_active_room_id && s_active_room_id[0] == '\0') {
            free(s_active_room_id); s_active_room_id = NULL;  /* "All" */
        }
    }
    nvs_close(h);
}

static void save_active_room_to_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_DEV, NVS_READWRITE, &h) != ESP_OK) return;
    if (s_active_room_id && s_active_room_id[0]) {
        nvs_set_str(h, NVS_KEY_DEV_ROOM, s_active_room_id);
    } else {
        nvs_erase_key(h, NVS_KEY_DEV_ROOM);
    }
    nvs_commit(h);
    nvs_close(h);
}

/* Show/hide the scroll-hint chevrons based on current scroll position
 * vs content size. Called from paint_room_tabs (after rebuild) and
 * from the scroll event so the cue updates as the user drags. */
static void update_tab_chevrons(void)
{
    bool show_l = false, show_r = false;
    if (s_tabs_row && lv_obj_is_valid(s_tabs_row) &&
        !lv_obj_has_flag(s_tabs_row, LV_OBJ_FLAG_HIDDEN)) {
        int32_t cont_w = lv_obj_get_width(s_tabs_row);
        int32_t scroll_x   = lv_obj_get_scroll_x(s_tabs_row);
        int32_t scroll_max = lv_obj_get_scroll_right(s_tabs_row); /* remaining R */
        /* >2 px slack avoids flicker at exact edges from subpixel
         * rounding during animations. */
        show_l = (scroll_x > 2);
        show_r = (scroll_max > 2);
        (void)cont_w;
    }
    if (s_tabs_chev_l) {
        (show_l ? lv_obj_remove_flag : lv_obj_add_flag)(s_tabs_chev_l, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_tabs_chev_r) {
        (show_r ? lv_obj_remove_flag : lv_obj_add_flag)(s_tabs_chev_r, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_tabs_scroll(lv_event_t *e)
{
    (void)e;
    update_tab_chevrons();
}

static void paint_room_tabs(void)
{
    if (!s_tabs_row || !lv_obj_is_valid(s_tabs_row)) return;
    uint32_t  n             = lv_obj_get_child_cnt(s_tabs_row);
    lv_obj_t *active_btn    = NULL;
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *btn = lv_obj_get_child(s_tabs_row, i);
        const char *btn_room = (const char *)lv_obj_get_user_data(btn);
        bool active = (btn_room == NULL && s_active_room_id == NULL) ||
                      (btn_room && s_active_room_id &&
                       strcmp(btn_room, s_active_room_id) == 0);
        lv_obj_set_style_bg_color(btn,
            active ? UI_COLOR_ACCENT_DIM : UI_COLOR_SURFACE_HI, 0);
        lv_obj_set_style_border_color(btn,
            active ? UI_COLOR_ACCENT : UI_COLOR_BORDER_DIM, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        if (active) active_btn = btn;
    }
    /* When the strip overflows (e.g. 10+ rooms), make sure the active
     * tab is in view — relevant on rebuild after a sticky room near
     * the tail of the list, or after the user taps a partially-visible
     * tab on the right side of the strip. */
    if (active_btn) {
        lv_obj_scroll_to_view(active_btn, LV_ANIM_OFF);
    }
    update_tab_chevrons();
}

static void select_room_id(const char *room_id)
{
    free(s_active_room_id);
    s_active_room_id = room_id ? strdup(room_id) : NULL;
    save_active_room_to_nvs();
    paint_room_tabs();
    s_page = 0;
    snapshot_from_cache();
    render_current_page();
}

static void on_all_tab_clicked(lv_event_t *e)
{
    (void)e;
    /* All is the whole account, never the room currently cached for
     * Control. Switching scope refetches every node; the spinner stays
     * up until that list arrives. */
    free(s_active_room_id);
    s_active_room_id = NULL;
    save_active_room_to_nvs();
    paint_room_tabs();
    s_page = 0;
    snapshot_from_cache();
    render_current_page();
}

static void on_room_tab_clicked(lv_event_t *e)
{
    /* user_data is our strdup'd copy of the room id. Filtering stays
     * local so the account-wide node cache is not replaced by one room. */
    const char *room_id = (const char *)lv_event_get_user_data(e);
    if (!room_id) {
        on_all_tab_clicked(e);
        return;
    }
    select_room_id(room_id);
}

static void on_room_tab_deleted(lv_event_t *e)
{
    free(lv_event_get_user_data(e));
}

static lv_obj_t *make_room_tab(lv_obj_t *parent, const char *label, const char *room_id)
{
    /* Strdup the id so the button owns it — survives any number of
     * cache replacements until the button itself is destroyed. */
    const char *shown = (label && label[0]) ? label : "?";
    const lv_font_t *font = text_has_cjk(shown) ? &ui_font_name_32 : &lv_font_montserrat_24;
    lv_point_t sz = {0, 0};
    lv_text_get_size(&sz, shown, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
    if (sz.x < 1) sz.x = 24;
    /* Cap a single chip so a long room name cannot cover the row or the
     * list. The row scrolls when the chips together are wider than the screen. */
    int bw = sz.x + 40;
    if (bw < 96) bw = 96;
    if (bw > 280) bw = 280;
    int label_w = bw - 32;
    if (label_w > sz.x + 4) label_w = sz.x + 4;

    char *owned_id = room_id ? strdup(room_id) : NULL;
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, bw, 44);
    lv_obj_set_style_min_width(btn, bw, 0);
    lv_obj_set_style_max_width(btn, bw, 0);
    lv_obj_set_style_flex_grow(btn, 0, 0);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_user_data(btn, owned_id);
    if (owned_id) lv_obj_add_event_cb(btn, on_room_tab_clicked, LV_EVENT_CLICKED, owned_id);
    else          lv_obj_add_event_cb(btn, on_all_tab_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(btn, on_room_tab_deleted, LV_EVENT_DELETE, owned_id);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, shown);
    lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(lbl, label_w);
    lv_obj_center(lbl);
    return btn;
}

/* Build / rebuild the tab strip from the active home's room list. Called
 * on screen build and whenever the data layer reports a fresh snapshot. */
static void rebuild_room_tabs(void)
{
    if (!s_tabs_row || !lv_obj_is_valid(s_tabs_row)) return;
    lv_obj_clean(s_tabs_row);

    if (s_title && lv_obj_is_valid(s_title)) lv_obj_remove_flag(s_title, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_tabs_row, LV_OBJ_FLAG_HIDDEN);
    if (s_tabs_chev_l) lv_obj_add_flag(s_tabs_chev_l, LV_OBJ_FLAG_HIDDEN);
    if (s_tabs_chev_r) lv_obj_add_flag(s_tabs_chev_r, LV_OBJ_FLAG_HIDDEN);

    /* Back ends near y=146, the subtitle near y=160. Chips sit at
     * y=196 with height 52, so they occupy 196..248. The list starts
     * below that. A hidden or not-yet-laid-out strip reports 0 and
     * would pull the list up over the header. */
    int32_t tabs_y = 196;
    int32_t tabs_h = 52;
    if (s_tabs_row && lv_obj_is_valid(s_tabs_row)) {
        int32_t y = lv_obj_get_y(s_tabs_row);
        int32_t h = lv_obj_get_height(s_tabs_row);
        if (y >= 160) tabs_y = y;
        if (h >= 40) tabs_h = h;
    }
    int32_t list_y = tabs_y + tabs_h + 16;
    int32_t list_h = 656 - list_y - 8;
    if (list_h < 160) list_h = 160;
    if (s_grid && lv_obj_is_valid(s_grid)) {
        lv_obj_set_height(s_grid, list_h);
        lv_obj_align(s_grid, LV_ALIGN_TOP_LEFT, 0, list_y);
    }

    /* All, then every created room. The Home group itself is not a
     * room. A non-home group with no child rooms is still a room.
     * Flex places the chips; positioning them before layout collapses
     * every chip onto x=0 and they draw on top of each other. */
    lv_obj_set_layout(s_tabs_row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(s_tabs_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_tabs_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    make_room_tab(s_tabs_row, "All", NULL);

    bool active_still_valid = (s_active_room_id == NULL);
    for (size_t h = 0; h < s_homes_count; h++) {
        if (!s_homes[h].is_home && s_homes[h].rooms_count == 0) {
            make_room_tab(s_tabs_row, s_homes[h].name, s_homes[h].id);
            if (s_active_room_id && s_homes[h].id &&
                strcmp(s_homes[h].id, s_active_room_id) == 0) {
                active_still_valid = true;
            }
        }
        for (size_t i = 0; i < s_homes[h].rooms_count; i++) {
            const rmaker_room_t *r = &s_homes[h].rooms[i];
            make_room_tab(s_tabs_row, r->name, r->id);
            if (s_active_room_id && r->id && strcmp(r->id, s_active_room_id) == 0) {
                active_still_valid = true;
            }
        }
    }

    /* The previously-active room may have vanished (home switched, room
     * deleted server-side). Fall back to "All" silently. */
    if (!active_still_valid) {
        free(s_active_room_id);
        s_active_room_id = NULL;
        save_active_room_to_nvs();
    }
    paint_room_tabs();
}

static void render_current_page(void)
{
    if (!s_grid || !lv_obj_is_valid(s_grid)) return;

    lv_obj_clean(s_grid);
    if (s_placeholder && lv_obj_is_valid(s_placeholder)) {
        lv_obj_delete(s_placeholder);
        s_placeholder = NULL;
    }

    rmaker_data_state_t st = rmaker_data_state();

    const char *placeholder = NULL;
    if (s_devs_count == 0) {
        if (st == RMAKER_DATA_STATE_NO_TOKEN) {
            placeholder = "Sign in via the companion app";
        } else if (st == RMAKER_DATA_STATE_INIT ||
                   st == RMAKER_DATA_STATE_FETCHING) {
            placeholder = "Loading devices...";
        } else if (st == RMAKER_DATA_STATE_ERROR) {
            placeholder = "Could not reach the cloud";
        } else {
            /* Tailor the empty-state message to the active filter so we
             * don't tell the user "no devices in your account" when in
             * fact they have devices, just not in the room/home they're
             * looking at. Only the All Devices view with an empty cache
             * legitimately means "nothing in the account". */
            rmaker_data_scope_t scope = rmaker_data_get_scope();
            if (s_active_room_id != NULL || scope == RMAKER_DATA_SCOPE_ROOM) {
                placeholder = "No devices in this room";
            } else if (scope == RMAKER_DATA_SCOPE_HOME) {
                placeholder = "No devices in this home";
            } else {
                placeholder = "No devices in your account yet";
            }
        }
    }

    if (placeholder) {
        s_placeholder = lv_label_create(s_screen);
        lv_label_set_text(s_placeholder, placeholder);
        lv_obj_set_style_text_color(s_placeholder, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(s_placeholder, &lv_font_montserrat_24, 0);
        lv_obj_align(s_placeholder, LV_ALIGN_CENTER, 0, 30);
        update_nav();
        return;
    }

    for (size_t i = 0; i < s_devs_count; i++) {
        const dev_view_t *v = &s_devs[i];

        tile_ctx_t *ctx = calloc(1, sizeof(*ctx));
        if (!ctx) continue;
        ctx->node_id      = v->node_id ? strdup(v->node_id) : NULL;
        ctx->device_name  = v->device_name ? strdup(v->device_name) : NULL;
        ctx->display_name = strdup(v->display_name ? v->display_name : (v->device_name ? v->device_name : "Device"));
        ctx->device_type  = v->device_type  ? strdup(v->device_type)  : NULL;
        ctx->param_name   = v->param_name   ? strdup(v->param_name)   : NULL;
        ctx->primary_text = v->primary_text ? strdup(v->primary_text) : NULL;
        ctx->room_name    = v->room_name    ? strdup(v->room_name)    : NULL;
        ctx->status_line  = v->status_line  ? strdup(v->status_line)  : NULL;
        ctx->online      = v->online;
        ctx->on          = v->on;
        ctx->writable    = v->writable;
        ctx->is_self     = v->is_self;
        ctx->has_color   = v->has_color;
        ctx->hue         = v->hue;
        ctx->sat         = v->sat;

        int32_t tw = s_geom.tile_w > 0 ? s_geom.tile_w : 280;
        int32_t th = s_geom.tile_h > 0 ? s_geom.tile_h : 180;
        lv_obj_t *row = lv_obj_create(s_grid);
        lv_obj_set_size(row, tw, th);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(row, ctx);
        lv_obj_add_event_cb(row, on_row_clicked, LV_EVENT_CLICKED, ctx);
        lv_obj_add_event_cb(row, on_tile_deleted, LV_EVENT_DELETE, ctx);
        paint_tile(row, ctx);
    }

    update_nav();
}

/* Refresh visible tiles in place from the latest cache snapshot.
 * Called from on_data_changed for live MQTT updates: walks the
 * currently-rendered s_grid children, finds each tile's matching
 * (node, device) in the cache, and repaints just the tiles whose
 * state actually changed. Cheap relative to a full re-snapshot +
 * tree rebuild, and flicker-free (paint_tile only touches the tile's
 * own children, not the tile itself). */
static void apply_live_update_to_visible_tiles(void)
{
    if (!s_grid || !lv_obj_is_valid(s_grid)) return;
    const char *self_node_id = esp_rmaker_get_node_id();
    uint32_t n = lv_obj_get_child_cnt(s_grid);
    if (n == 0) return;

    rmaker_data_lock();
    size_t                count = 0;
    const rmaker_node_t  *nodes = rmaker_data_nodes(&count);

    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *tile = lv_obj_get_child(s_grid, i);
        if (!tile) continue;
        tile_ctx_t *ctx = (tile_ctx_t *)lv_obj_get_user_data(tile);
        if (!ctx || !ctx->node_id || !ctx->device_name) continue;

        /* Locate this tile's node + device in the current cache. */
        const rmaker_node_t   *node = NULL;
        const rmaker_device_t *dev  = NULL;
        for (size_t k = 0; k < count; k++) {
            if (nodes[k].id && strcmp(nodes[k].id, ctx->node_id) == 0) {
                node = &nodes[k];
                for (size_t d = 0; d < node->devices_count; d++) {
                    if (node->devices[d].name &&
                        strcmp(node->devices[d].name, ctx->device_name) == 0) {
                        dev = &node->devices[d];
                        break;
                    }
                }
                break;
            }
        }
        if (!node || !dev) continue;

        /* Recompute tile state from the cache. */
        bool         new_online  = node->online;
        bool         new_on      = false;
        bool         new_writable = false;
        const char  *new_param_name  = NULL;
        char        *new_primary_text = NULL;
        const char  *new_display_name = dev->display_name ? dev->display_name : dev->name;
        if (dev->primary_param) {
            for (size_t p = 0; p < dev->params_count; p++) {
                const rmaker_param_t *par = &dev->params[p];
                if (strcmp(par->name, dev->primary_param) != 0) continue;
                if (par->dtype == RMAKER_PARAM_BOOL) {
                    new_param_name = par->name;
                    new_writable   = par->writable;
                    new_on         = par->value.b;
                } else {
                    new_primary_text = format_param_value(par);
                }
                break;
            }
        }
        bool sensor = is_sensor_names(dev->type, dev->name, new_display_name);
        if (sensor) {
            new_param_name = NULL;
            new_writable = false;
            new_on = false;
            free(new_primary_text);
            new_primary_text = format_reading(find_temperature(dev));
        }

        bool new_color = false;
        int new_hue = 0;
        int new_sat = 100;
        if (!sensor) read_light_color(dev, &new_color, &new_hue, &new_sat);
        char *new_status = sensor ? strdup(new_online ? "" : "Offline")
                                  : make_status_line(dev, new_online, new_on);
        char *new_room = room_name_for_node(node->id);
        bool changed = (ctx->online   != new_online)   ||
                       (ctx->on       != new_on)       ||
                       (ctx->writable != new_writable) ||
                       ((ctx->display_name == NULL) != (new_display_name == NULL)) ||
                       (ctx->display_name && new_display_name &&
                        strcmp(ctx->display_name, new_display_name) != 0) ||
                       ((ctx->primary_text == NULL) != (new_primary_text == NULL)) ||
                       (ctx->primary_text && new_primary_text &&
                        strcmp(ctx->primary_text, new_primary_text) != 0) ||
                       ((ctx->status_line == NULL) != (new_status == NULL)) ||
                       (ctx->status_line && new_status &&
                        strcmp(ctx->status_line, new_status) != 0) ||
                       ((ctx->room_name == NULL) != (new_room == NULL)) ||
                       (ctx->room_name && new_room && strcmp(ctx->room_name, new_room) != 0) ||
                       (ctx->has_color != new_color) ||
                       (ctx->hue != new_hue) ||
                       (ctx->sat != new_sat);

        if (changed) {
            ctx->online   = new_online;
            ctx->on       = new_on;
            ctx->writable = new_writable;
            ctx->has_color = new_color;
            ctx->hue = new_hue;
            ctx->sat = new_sat;
            ctx->is_self  = (self_node_id && strcmp(node->id, self_node_id) == 0);
            free(ctx->status_line);
            ctx->status_line = new_status;
            new_status = NULL;
            free(ctx->room_name);
            ctx->room_name = new_room;
            new_room = NULL;
            if (new_param_name) {
                if (!ctx->param_name || strcmp(ctx->param_name, new_param_name) != 0) {
                    free(ctx->param_name);
                    ctx->param_name = strdup(new_param_name);
                }
            } else {
                free(ctx->param_name);
                ctx->param_name = NULL;
            }
            if (new_display_name &&
                (!ctx->display_name || strcmp(ctx->display_name, new_display_name) != 0)) {
                free(ctx->display_name);
                ctx->display_name = strdup(new_display_name);
            }
            free(ctx->primary_text);
            ctx->primary_text = new_primary_text;     /* transfers ownership */
            paint_tile(tile, ctx);
        } else {
            free(new_primary_text);
        }
        free(new_status);
        free(new_room);
    }
    rmaker_data_unlock();
}

static void hide_spinner(void)
{
    if (s_spin_box && lv_obj_is_valid(s_spin_box)) lv_obj_delete(s_spin_box);
    s_spin_box = NULL;
}

static void show_spinner(void)
{
    if (!s_screen || !lv_obj_is_valid(s_screen)) return;
    hide_spinner();
    s_spin_box = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_spin_box);
    lv_obj_set_size(s_spin_box, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_spin_box, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_spin_box, LV_OPA_50, 0);
    lv_obj_add_flag(s_spin_box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_spin_box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *spin = lv_spinner_create(s_spin_box);
    lv_obj_set_size(spin, 84, 84);
    lv_spinner_set_anim_params(spin, 900, 70);
    lv_obj_set_style_arc_width(spin, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_width(spin, 8, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0x2A3348), LV_PART_MAIN);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0x4FC3F7), LV_PART_INDICATOR);
    lv_obj_align(spin, LV_ALIGN_CENTER, 0, -16);

    lv_obj_t *lbl = lv_label_create(s_spin_box);
    lv_label_set_text(lbl, "Refreshing");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 48);
    lv_obj_move_foreground(s_spin_box);
}

static void finish_reload_if_ready(void)
{
    if (!s_reloading || !s_nodes_done || !s_homes_done) return;
    s_reloading = false;
    s_force_resnapshot = false;
    hide_spinner();
    if (!s_screen || !lv_obj_is_valid(s_screen)) return;
    rebuild_room_tabs();
    snapshot_from_cache();
    render_current_page();
}

typedef struct {
    uint32_t epoch;
    rmaker_home_t *homes;
    size_t count;
    esp_err_t err;
} homes_res_t;

static void post_lvgl(lv_async_cb_t fn, void *arg)
{
    bsp_display_lock(0);
    lv_async_call(fn, arg);
    bsp_display_unlock();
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
    if (r->err == ESP_OK) {
        if (s_homes) rmaker_home_array_free(s_homes, s_homes_count);
        s_homes = r->homes;
        s_homes_count = r->count;
    } else if (r->homes) {
        rmaker_home_array_free(r->homes, r->count);
    }
    free(r);
    if (s_reloading) {
        s_homes_done = true;
        finish_reload_if_ready();
    } else {
        rebuild_room_tabs();
        snapshot_from_cache();
        render_current_page();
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

static void request_homes(void)
{
    rmaker_data_request_homes_list_fetch(on_homes_fetched, NULL);
}

// Background cache update arrived (refresh completed, set_param landed).
// User explicitly didn't want browse-time auto-refresh churn, so we only
// re-snapshot if the cache structure actually changed (different device
// count). Tap-time optimistic paints handle the common state-flip case.
static void on_data_changed(void *user_data)
{
    (void)user_data;
    if (ui_welcome_is_active()) return;
    if (!s_screen || !lv_obj_is_valid(s_screen)) return;
    if (lv_screen_active() != s_screen) return;

    rmaker_data_state_t st = rmaker_data_state();

    // Reload waits until the full fetch lands, then redraws devices,
    // names and params together with the homes/rooms callback.
    if (s_force_resnapshot &&
        (st == RMAKER_DATA_STATE_READY || st == RMAKER_DATA_STATE_ERROR)) {
        s_force_resnapshot = false;
        if (s_reloading) {
            s_nodes_done = true;
            finish_reload_if_ready();
            return;
        }
        rebuild_room_tabs();
        snapshot_from_cache();
        render_current_page();
        return;
    }

    // Background notify: re-snapshot only if device structure changed
    // (count differs). Avoids churning the user's current page on every
    // optimistic-toggle / set_param round-trip.
    rmaker_data_lock();
    size_t                count       = 0;
    const rmaker_node_t  *nodes       = rmaker_data_nodes(&count);
    size_t                total_devs  = 0;
    for (size_t i = 0; i < count; i++) {
        if (node_is_self(nodes[i].id)) continue;
        total_devs += nodes[i].devices_count;
    }
    rmaker_data_unlock();

    if (total_devs != s_devs_count) {
        rebuild_room_tabs();
        snapshot_from_cache();
        render_current_page();
    } else {
        /* Structure unchanged but values may have moved (live MQTT
         * push, lightweight refresh merge, etc.). Repaint affected
         * tiles only — no LVGL tree rebuild, no flicker. */
        apply_live_update_to_visible_tiles();
    }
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
    s_nodes_done = false;
    s_homes_done = false;
    s_force_resnapshot = true;
    show_spinner();
    /* Full node fetch refreshes devices, names, params and online state.
     * The homes list refreshes All / room membership. The spinner stays
     * up until both land. */
    rmaker_data_request_full_refresh();
    request_homes();
}

static void on_screen_deleted(lv_event_t *e)
{
    /* Stale-handler guard: if a Tile-size-change invalidation built a new
     * s_screen before the old one was actually destroyed, this delete
     * event is for the OLD screen — leave the new statics alone. */
    if (lv_event_get_target_obj(e) != s_screen) return;
    rmaker_data_subscribe(NULL, NULL);
    s_epoch++;
    s_reloading = false;
    s_spin_box = NULL;
    if (s_homes) rmaker_home_array_free(s_homes, s_homes_count);
    s_homes = NULL;
    s_homes_count = 0;
    clear_devs();
    s_screen      = NULL;
    s_grid        = NULL;
    s_placeholder = NULL;
    s_btn_prev    = NULL;
    s_btn_next    = NULL;
    s_lbl_page    = NULL;
    s_tabs_row    = NULL;
    s_tabs_chev_l = NULL;
    s_tabs_chev_r = NULL;
    s_title       = NULL;
    s_subtitle    = NULL;
    s_back        = NULL;
    /* s_active_room_id intentionally NOT freed — it's also stored in
     * NVS but the in-memory copy lets us match against the new home's
     * rooms when the screen rebuilds, keeping the sticky-room behaviour
     * across navigation. */
    // s_page intentionally NOT reset — preserved across screen rebuilds so
    // returning from the device-detail screen keeps the user on the page
    // they were browsing. snapshot_from_cache() / render_current_page()
    // clamps it back to a valid range if the device count shrinks.
}

/* Set by ui_devices_invalidate() — Settings → Tile size flips this when
 * the user picks a different preset, since the grid's geometry is baked
 * into s_grid at build time. Scope changes don't need this; the
 * rebuild_room_tabs() call on every show handles tab strip + nav-row
 * repositioning. */
static bool s_screen_dirty = false;

void ui_devices_invalidate(void)
{
    s_screen_dirty = true;
}

static void build_devices(void)
{
    /* Resolve the persisted device tile-size preset (Small / Medium /
     * Large) into geometry numbers + fonts before we build the grid. */
    tile_size_geom(TILE_SCOPE_DEVICES, tile_size_get(TILE_SCOPE_DEVICES), &s_geom);

    s_screen = lv_obj_create(NULL);
    ui_theme_apply_root(s_screen);
    ui_theme_add_accent_strip(s_screen, lv_color_hex(0x4FC3F7));
    lv_obj_add_event_cb(s_screen, on_screen_deleted, LV_EVENT_DELETE, NULL);

    ui_status_bar_create_node(s_screen, "Home  >  Devices");

    s_back = ui_theme_make_back_btn(s_screen, on_back_clicked);
    lv_obj_align(s_back, LV_ALIGN_TOP_LEFT, 0, 80);

    lv_obj_t *reload = lv_button_create(s_screen);
    ui_theme_style_back_btn(reload);
    lv_obj_align(reload, LV_ALIGN_TOP_RIGHT, 0, 80);
    lv_obj_add_event_cb(reload, on_reload_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *reload_lbl = lv_label_create(reload);
    lv_label_set_text(reload_lbl, "Reload");
    lv_obj_center(reload_lbl);

    s_title = lv_label_create(s_screen);
    lv_label_set_text(s_title, "All devices");
    lv_obj_set_style_text_color(s_title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_title, &lv_font_montserrat_32, 0);
    lv_obj_set_width(s_title, 640);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_CLIP);
    lv_obj_align_to(s_title, s_back, LV_ALIGN_OUT_RIGHT_MID, 24, 0);

    s_subtitle = lv_label_create(s_screen);
    lv_label_set_text(s_subtitle, "0 devices");
    lv_obj_set_style_text_color(s_subtitle, lv_color_hex(0xFFB443), 0);
    lv_obj_set_style_text_font(s_subtitle, &lv_font_montserrat_20, 0);
    lv_obj_set_width(s_subtitle, 640);
    lv_label_set_long_mode(s_subtitle, LV_LABEL_LONG_CLIP);
    lv_obj_align_to(s_subtitle, s_title, LV_ALIGN_OUT_BOTTOM_LEFT, 0, 4);

    load_active_room_from_nvs();
    s_tabs_row = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_tabs_row);
    lv_obj_set_size(s_tabs_row, LV_PCT(100), 52);
    lv_obj_align(s_tabs_row, LV_ALIGN_TOP_LEFT, 0, 196);
    lv_obj_set_flex_flow(s_tabs_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_tabs_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_tabs_row, 12, 0);
    lv_obj_set_scroll_dir(s_tabs_row, LV_DIR_HOR);
    lv_obj_set_scrollbar_mode(s_tabs_row, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(s_tabs_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_tabs_row, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_tabs_row, on_tabs_scroll, LV_EVENT_SCROLL, NULL);

    s_grid = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_grid);
    lv_obj_set_width(s_grid, LV_PCT(100));
    lv_obj_set_height(s_grid, 380);
    lv_obj_align(s_grid, LV_ALIGN_TOP_LEFT, 0, 264);
    lv_obj_set_flex_flow(s_grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(s_grid, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(s_grid, s_geom.col_gap > 0 ? s_geom.col_gap : 16, 0);
    lv_obj_set_style_pad_row(s_grid, s_geom.row_gap > 0 ? s_geom.row_gap : 16, 0);
    lv_obj_set_scroll_dir(s_grid, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_grid, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(s_grid, LV_OBJ_FLAG_SCROLLABLE);

    ui_nav_mark_persistent(s_screen);
}

static void adopt_homes_cache(void)
{
    rmaker_home_t *homes = NULL;
    size_t count = 0;
    if (!ui_homes_copy(&homes, &count)) return;
    if (s_homes) rmaker_home_array_free(s_homes, s_homes_count);
    s_homes = homes;
    s_homes_count = count;
}

void ui_devices_apply_prefetch(void)
{
    if (ui_welcome_is_active()) return;
    if (!s_screen || !lv_obj_is_valid(s_screen)) return;
    if (lv_screen_active() != s_screen || s_reloading) return;
    adopt_homes_cache();
    rebuild_room_tabs();
    snapshot_from_cache();
    render_current_page();
}

/* Re-run the data-driven parts of the screen on every show. Cheap
 * (room-tab rebuild + snapshot + repaint) and ensures the screen
 * reflects the cache + active home/room RIGHT NOW even if changes
 * arrived while another screen was in focus.
 *
 * rmaker_data_subscribe is reclaimed every time too — it's single-
 * subscriber, so Scenes / Device-detail steal it on their show. Without
 * re-subscribing here a persistent Devices would stop receiving MQTT
 * push updates after the first navigation away.
 *
 * Network refresh happens at boot and from Reload. Opening the page
 * only paints the cache. */
static void refresh_devices(void)
{
    rmaker_data_subscribe(on_data_changed, NULL);
    adopt_homes_cache();
    rebuild_room_tabs();
    snapshot_from_cache();
    render_current_page();
}

void ui_show_devices(void)
{
    ui_set_settings_back(ui_show_devices);
    bsp_display_lock(0);

    /* Tile-size change invalidates the grid geometry. Force a full
     * rebuild by destroying the cached screen — its DELETE handler
     * clears the statics so build_devices() runs cleanly. */
    if (s_screen && s_screen_dirty) {
        lv_obj_delete(s_screen);
        s_screen = NULL;
        s_screen_dirty = false;
    }

    if (!s_screen) build_devices();
    /* Load first so the screen has its real size. Laying the rows out
     * before that stacks every card and the room chips on top of each
     * other, and it only happens on the first visit. */
    ui_nav_load(s_screen);
    lv_obj_update_layout(s_screen);
    refresh_devices();
    if (s_back && lv_obj_is_valid(s_back) && s_title && lv_obj_is_valid(s_title)) {
        lv_obj_align_to(s_title, s_back, LV_ALIGN_OUT_RIGHT_MID, 24, 0);
    }
    if (s_title && lv_obj_is_valid(s_title) && s_subtitle && lv_obj_is_valid(s_subtitle)) {
        lv_obj_align_to(s_subtitle, s_title, LV_ALIGN_OUT_BOTTOM_LEFT, 0, 4);
    }
    lv_obj_update_layout(s_screen);

    /* Handshake runs on the warm task. Copy ids here, under the display
     * lock, while s_devs is stable. */
    const char *warm_ids[16];
    size_t warm_n = 0;
    for (size_t i = 0; i < s_devs_count && warm_n < 16; i++) {
        if (!s_devs[i].online || s_devs[i].is_self || !s_devs[i].node_id || !s_devs[i].node_id[0]) {
            continue;
        }
        bool dup = false;
        for (size_t j = 0; j < warm_n; j++) {
            if (strcmp(warm_ids[j], s_devs[i].node_id) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            warm_ids[warm_n++] = s_devs[i].node_id;
        }
    }
    app_node_ctrl_warm_nodes(warm_ids, warm_n);

    bsp_display_unlock();
}
