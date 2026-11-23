#include "ui.h"
#include "ui_nav.h"
#include "ui_prefetch.h"
#include "screen_welcome.h"
#include "theme.h"
#include "icons.h"
#include "status_bar.h"
#include "prov_panel.h"
#include "app_brightness.h"
#include "display_rotation.h"
#include "screen_idle.h"
#include "tile_size.h"
#include "user_profile.h"
#include "rmaker_data.h"
#include "esp_log.h"
#include "esp_rmaker_utils.h"
#include "esp_rmaker_core.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "bsp/m5stack_tab5.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LV_FONT_DECLARE(ui_font_name_32);

static bool text_has_cjk(const char *s)
{
    if (!s) return false;
    for (const char *p = s; *p; p++) {
        if ((uint8_t)*p >= 0x80) return true;
    }
    return false;
}

static const lv_font_t *name_font(const char *s)
{
    return text_has_cjk(s) ? &ui_font_name_32 : &lv_font_montserrat_32;
}

static const char *TAG = "ui_settings";

static lv_obj_t *s_screen        = NULL;
static lv_obj_t *s_brightness_lbl = NULL;

/* Devices view scope — segmented button + selection rows + active modal.
 * The cached homes list is fetched async via rmaker_data on settings
 * open; both pickers consume it. We never re-render labels from a
 * worker callback directly — async results hop to LVGL via lv_async_call. */
static lv_obj_t      *s_view_scope_btns[3] = { NULL, NULL, NULL };
static lv_obj_t      *s_view_home_row      = NULL;
static lv_obj_t      *s_view_room_row      = NULL;
static lv_obj_t      *s_view_home_lbl      = NULL;
static lv_obj_t      *s_view_room_lbl      = NULL;
static lv_obj_t      *s_view_modal         = NULL;
static rmaker_home_t *s_homes_cache        = NULL;
static size_t         s_homes_cache_count  = 0;
/* What the user clicked to open the picker — captured BEFORE any modal
 * is shown so we can distinguish "Home view" from "Room view" intent
 * even when the cache hasn't loaded yet (loading homes is async, the
 * tap result lands later). Sentinel ALL_DEVICES means "no pending
 * intent". Cleared on modal dismiss / consumption. */
static rmaker_data_scope_t s_view_pending_intent = RMAKER_DATA_SCOPE_ALL_DEVICES;
// Network section labels — repainted live by net_status_changed() when
// prov_panel notifies of a state change.
static lv_obj_t *s_net_ssid_lbl   = NULL;
static lv_obj_t *s_net_ip_lbl     = NULL;
static lv_obj_t *s_net_status_lbl = NULL;
// Profile section labels — repainted by profile_changed() when
// user_profile notifies of a fresh /v1/user response.
static lv_obj_t *s_profile_name_lbl = NULL;
static lv_obj_t *s_profile_user_lbl = NULL;
static lv_obj_t *s_rooms_count_lbl = NULL;
static lv_obj_t *s_devs_count_lbl = NULL;
static lv_obj_t *s_ram_int_lbl = NULL;
static lv_obj_t *s_ram_ext_lbl = NULL;

static void paint_ram_labels(void);

/* Back-target memo: set by whichever top-level screen most recently
 * pushed Settings via the status-bar gear. Defaults to Home. */
static ui_screen_show_fn_t s_back = NULL;

void ui_set_settings_back(ui_screen_show_fn_t fn)
{
    s_back = fn;
}

static void on_back_clicked(lv_event_t *e)
{
    (void)e;
    if (s_back) s_back();
    else        ui_show_home();
}

static void on_brightness_changed(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_current_target_obj(e);
    int v = (int)lv_slider_get_value(slider);
    app_brightness_set(v);
    if (s_brightness_lbl) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d%%", v);
        lv_label_set_text(s_brightness_lbl, buf);
    }
}

static void on_brightness_released(lv_event_t *e)
{
    (void)e;
    app_brightness_store();
}

static void on_orientation_clicked(lv_event_t *e)
{
    (void)e;
    display_rotation_toggle();
    ESP_LOGI(TAG, "orientation toggled");
}

/* Forward decls so build_tile_size_row below can use the row helpers
 * defined later in the file. */
static lv_obj_t *make_row(lv_obj_t *parent);
static void add_row_label(lv_obj_t *row, const char *text, int width);

/* Tile-size segmented button helpers ------------------------------------ */

/* Three peer buttons share one row per scope. Each button's user_data
 * encodes both the scope (high byte) and the value (low byte) so a single
 * click handler routes to the right tile_size_set call. */
typedef struct {
    lv_obj_t    *btns[3];
    tile_scope_t scope;
} tile_size_btn_set_t;

static tile_size_btn_set_t s_dev_btns  = { .scope = TILE_SCOPE_DEVICES };
static tile_size_btn_set_t s_scn_btns  = { .scope = TILE_SCOPE_SCENES  };

static void paint_tile_size_btns(tile_size_btn_set_t *set)
{
    if (!set) return;
    tile_size_t cur = tile_size_get(set->scope);
    for (int i = 0; i < 3; i++) {
        lv_obj_t *btn = set->btns[i];
        if (!btn || !lv_obj_is_valid(btn)) continue;
        bool active = ((tile_size_t)i == cur);
        lv_obj_set_style_bg_color(btn,
            active ? UI_COLOR_HOME_DIM : UI_COLOR_SURFACE_HI, 0);
        lv_obj_set_style_border_color(btn,
            active ? UI_COLOR_HOME : UI_COLOR_BORDER_DIM, 0);
    }
}

/* Pack scope+value into the single void* user_data slot. */
#define PACK_SCOPE_VAL(scope, val)  ((void *)(intptr_t)(((scope) << 8) | (val)))
#define UNPACK_SCOPE(p)             ((tile_scope_t)(((intptr_t)(p) >> 8) & 0xFF))
#define UNPACK_VAL(p)               ((tile_size_t)((intptr_t)(p) & 0xFF))

static void on_tile_size_clicked(lv_event_t *e)
{
    void *ud = lv_event_get_user_data(e);
    tile_scope_t scope = UNPACK_SCOPE(ud);
    tile_size_t  v     = UNPACK_VAL(ud);
    tile_size_set(scope, v);
    paint_tile_size_btns(scope == TILE_SCOPE_SCENES ? &s_scn_btns : &s_dev_btns);
    /* Geometry is baked into the cached Devices screen's grid; nudge it
     * to rebuild next show. (Scenes screen isn't persisted, so no
     * matching call for TILE_SCOPE_SCENES — its next show rebuilds
     * anyway.) */
    if (scope == TILE_SCOPE_DEVICES) {
        ui_devices_invalidate();
    }
}

/* Screen-timeout segmented buttons ----------------------------------------
 * Same segmented-button visual style as tile-size but four presets and a
 * different setter. Off / 30s / 1m / 5m covers the reasonable range
 * (always-on wall mount through bedside fast-sleep). */

#define IDLE_PRESETS 4
static lv_obj_t *s_idle_btns[IDLE_PRESETS]    = { NULL };
static const uint32_t s_idle_values[IDLE_PRESETS] = { 0, 30, 60, 300 };

static void paint_idle_btns(void)
{
    uint32_t cur = screen_idle_get_timeout();
    for (int i = 0; i < IDLE_PRESETS; i++) {
        lv_obj_t *btn = s_idle_btns[i];
        if (!btn || !lv_obj_is_valid(btn)) continue;
        bool active = (s_idle_values[i] == cur);
        lv_obj_set_style_bg_color(btn,
            active ? UI_COLOR_HOME_DIM : UI_COLOR_SURFACE_HI, 0);
        lv_obj_set_style_border_color(btn,
            active ? UI_COLOR_HOME : UI_COLOR_BORDER_DIM, 0);
    }
}

static void on_idle_clicked(lv_event_t *e)
{
    uint32_t v = (uint32_t)(intptr_t)lv_event_get_user_data(e);
    screen_idle_set_timeout(v);
    paint_idle_btns();
}

/* Build one Settings row with three segmented buttons (Small/Medium/Large)
 * for the given scope. Stores button refs in `set` so the active one can
 * be highlighted. */
static void build_tile_size_row(lv_obj_t *list, const char *label,
                                tile_scope_t scope, tile_size_btn_set_t *set)
{
    lv_obj_t *row = make_row(list);
    add_row_label(row, label, 220);

    lv_obj_t *spacer = lv_obj_create(row);
    lv_obj_remove_style_all(spacer);
    lv_obj_set_height(spacer, 1);
    lv_obj_set_flex_grow(spacer, 1);

    static const char *labels[3] = { "Small", "Medium", "Large" };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *btn = lv_button_create(row);
        lv_obj_set_size(btn, 156, 64);
        lv_obj_set_style_radius(btn, 12, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_add_event_cb(btn, on_tile_size_clicked, LV_EVENT_CLICKED,
                            PACK_SCOPE_VAL(scope, i));
        lv_obj_t *btn_lbl = lv_label_create(btn);
        lv_label_set_text(btn_lbl, labels[i]);
        lv_obj_set_style_text_color(btn_lbl, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(btn_lbl, &lv_font_montserrat_32, 0);
        lv_obj_center(btn_lbl);

        set->btns[i] = btn;
    }
    set->scope = scope;
    paint_tile_size_btns(set);
}

/* ---- Devices view scope ----------------------------------------------- */

/* Forward decls — modal builders reference each other. */
static void open_home_picker_modal(void);
static void open_room_picker_modal(const rmaker_home_t *home);
static void close_view_modal(void);

/* Find a home in the cached list by id. NULL if not present. */
static const rmaker_home_t *find_home_by_id(const char *home_id)
{
    if (!home_id || !s_homes_cache) return NULL;
    for (size_t i = 0; i < s_homes_cache_count; i++) {
        if (s_homes_cache[i].id && strcmp(s_homes_cache[i].id, home_id) == 0) {
            return &s_homes_cache[i];
        }
    }
    return NULL;
}

static const char *find_room_name(const rmaker_home_t *home, const char *room_id)
{
    if (!home || !room_id) return NULL;
    for (size_t i = 0; i < home->rooms_count; i++) {
        if (home->rooms[i].id && strcmp(home->rooms[i].id, room_id) == 0) {
            return home->rooms[i].name;
        }
    }
    return NULL;
}

/* Repaint the scope buttons + show/hide the home/room rows + sync the
 * value labels to the current rmaker_data scope. Safe to call from any
 * code path that holds the LVGL lock. */
static void paint_view_section(void)
{
    /* Status bar's centered banner mirrors the active scope; repaint
     * it whenever the View section repaints itself so a scope change
     * is visible without leaving Settings. */
    ui_refresh_controller_name();

    if (!s_view_scope_btns[0] || !lv_obj_is_valid(s_view_scope_btns[0])) return;

    rmaker_data_scope_t scope = rmaker_data_get_scope();
    for (int i = 0; i < 3; i++) {
        bool active = (i == (int)scope);
        lv_obj_set_style_bg_color(s_view_scope_btns[i],
            active ? UI_COLOR_HOME_DIM : UI_COLOR_SURFACE_HI, 0);
        lv_obj_set_style_border_color(s_view_scope_btns[i],
            active ? UI_COLOR_HOME : UI_COLOR_BORDER_DIM, 0);
    }

    bool show_home = (scope != RMAKER_DATA_SCOPE_ALL_DEVICES);
    bool show_room = (scope == RMAKER_DATA_SCOPE_ROOM);
    if (s_view_home_row) {
        if (show_home) lv_obj_remove_flag(s_view_home_row, LV_OBJ_FLAG_HIDDEN);
        else           lv_obj_add_flag(s_view_home_row, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_view_room_row) {
        if (show_room) lv_obj_remove_flag(s_view_room_row, LV_OBJ_FLAG_HIDDEN);
        else           lv_obj_add_flag(s_view_room_row, LV_OBJ_FLAG_HIDDEN);
    }

    /* Resolve names from the cached homes list if available; otherwise
     * fall back to "Loading..." while the async fetch is in flight. */
    if (s_view_home_lbl && lv_obj_is_valid(s_view_home_lbl)) {
        const char *home_id = rmaker_data_get_scope_home_id();
        const rmaker_home_t *h = find_home_by_id(home_id);
        if (!home_id) lv_label_set_text(s_view_home_lbl, "—");
        else if (h && h->name) lv_label_set_text(s_view_home_lbl, h->name);
        else lv_label_set_text(s_view_home_lbl, "...");
        lv_obj_set_style_text_font(s_view_home_lbl,
                                   name_font(lv_label_get_text(s_view_home_lbl)), 0);
    }
    if (s_view_room_lbl && lv_obj_is_valid(s_view_room_lbl)) {
        const char *home_id = rmaker_data_get_scope_home_id();
        const char *room_id = rmaker_data_get_scope_room_id();
        const rmaker_home_t *h = find_home_by_id(home_id);
        const char *rn = find_room_name(h, room_id);
        if (!room_id) lv_label_set_text(s_view_room_lbl, "—");
        else if (rn) lv_label_set_text(s_view_room_lbl, rn);
        else lv_label_set_text(s_view_room_lbl, "...");
        lv_obj_set_style_text_font(s_view_room_lbl,
                                   name_font(lv_label_get_text(s_view_room_lbl)), 0);
    }
}

/* Async homes-list landed on the worker task — hop to LVGL and refresh
 * the View section. Consumes ownership of `homes`. */
typedef struct {
    rmaker_home_t *homes;
    size_t         count;
    esp_err_t      err;
} homes_fetch_result_t;

static void paint_space_counts(void);

static void adopt_settings_homes(void)
{
    rmaker_home_t *homes = NULL;
    size_t count = 0;
    if (!ui_homes_copy(&homes, &count)) return;
    if (s_homes_cache) rmaker_home_array_free(s_homes_cache, s_homes_cache_count);
    s_homes_cache = homes;
    s_homes_cache_count = count;
    paint_view_section();
    paint_space_counts();
}

void ui_settings_apply_prefetch(void)
{
    if (ui_welcome_is_active()) return;
    if (!s_screen || !lv_obj_is_valid(s_screen)) return;
    if (lv_screen_active() != s_screen) return;
    adopt_settings_homes();
}

static void apply_homes_fetch_on_lvgl(void *arg)
{
    homes_fetch_result_t *r = (homes_fetch_result_t *)arg;
    if (s_homes_cache) {
        rmaker_home_array_free(s_homes_cache, s_homes_cache_count);
    }
    s_homes_cache       = r->homes;
    s_homes_cache_count = r->count;

    paint_view_section();
    paint_space_counts();

    /* If a modal is currently showing the "Loading homes..." placeholder
     * (user tapped Home or Room while the async fetch was in flight),
     * re-open it now with the populated cache. The chain flag survives
     * the re-open — on_home_row_clicked picks it up after a home tap. */
    if (s_view_pending_intent != RMAKER_DATA_SCOPE_ALL_DEVICES ||
        (s_view_modal && lv_obj_is_valid(s_view_modal))) {
        open_home_picker_modal();
    }
    free(r);
}

static void on_homes_fetch_done(rmaker_home_t *homes, size_t count,
                                esp_err_t err, void *user)
{
    (void)user;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "homes fetch failed: 0x%x", (unsigned)err);
        if (homes) rmaker_home_array_free(homes, count);
        return;
    }
    ui_homes_store(homes, count);
    homes_fetch_result_t *r = malloc(sizeof(*r));
    if (!r) {
        rmaker_home_array_free(homes, count);
        return;
    }
    r->homes = homes; r->count = count; r->err = err;
    /* Worker → LVGL marshalling. lv_async_call runs r on the LVGL
     * task before the next refresh tick. */
    lv_async_call(apply_homes_fetch_on_lvgl, r);
}

static void request_homes_fetch(void)
{
    rmaker_data_request_homes_list_fetch(on_homes_fetch_done, NULL);
}

/* ---- View modal (home / room picker) ---------------------------------- */

static void close_view_modal(void)
{
    if (!s_view_modal) return;
    lv_obj_delete_async(s_view_modal);
    s_view_modal = NULL;
    /* The pending intent is tied to the current modal flow. If the
     * user dismisses without picking, the intent is gone — don't
     * carry it into a fresh tap on a different scope button. */
    s_view_pending_intent = RMAKER_DATA_SCOPE_ALL_DEVICES;
}

static void on_modal_overlay_clicked(lv_event_t *e)
{
    /* Only the overlay itself dismisses; clicks on the card / list rows
     * have a different target. */
    if (lv_event_get_target(e) == lv_event_get_current_target(e)) {
        close_view_modal();
    }
}

static lv_obj_t *make_modal_card(const char *title)
{
    lv_obj_t *ov = lv_obj_create(lv_layer_top());
    s_view_modal = ov;
    lv_obj_remove_style_all(ov);
    lv_obj_set_size(ov, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(ov, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_70, 0);
    lv_obj_remove_flag(ov, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ov, on_modal_overlay_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = lv_obj_create(ov);
    lv_obj_set_size(card, 720, 540);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 24, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 24, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(card, 12, 0);

    lv_obj_t *title_lbl = lv_label_create(card);
    lv_label_set_text(title_lbl, title);
    lv_obj_set_style_text_color(title_lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title_lbl, &lv_font_montserrat_32, 0);
    return card;
}

static lv_obj_t *make_modal_list_row(lv_obj_t *list, const char *text,
                                     lv_event_cb_t cb, void *user)
{
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 80);
    lv_obj_set_style_bg_color(row, UI_COLOR_SURFACE_HI, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_pad_hor(row, 20, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user);

    lv_obj_t *lbl = lv_label_create(row);
    lv_label_set_text(lbl, text ? text : "?");
    lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(lbl, name_font(text), 0);
    lv_obj_set_flex_grow(lbl, 1);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    return row;
}

/* Click-handler user_data for picker rows is the home (or room) index
 * within the current cache, encoded as intptr_t. The pending intent
 * (HOME vs ROOM) was captured when the user tapped the scope button —
 * we consume it here to decide whether to commit a HOME selection or
 * chain into the room picker. */
static void on_home_row_clicked(lv_event_t *e)
{
    intptr_t idx = (intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || (size_t)idx >= s_homes_cache_count) return;
    const rmaker_home_t *h = &s_homes_cache[idx];

    rmaker_data_scope_t intent = s_view_pending_intent;
    /* close_view_modal() resets the intent — capture before close. */
    bool chain_to_room = (intent == RMAKER_DATA_SCOPE_ROOM);
    close_view_modal();
    if (chain_to_room) {
        /* User wanted Room view. Re-open as room picker for this home
         * so the room selection can be made. Restore the intent so the
         * room handler also knows the user chose ROOM. */
        s_view_pending_intent = RMAKER_DATA_SCOPE_ROOM;
        open_room_picker_modal(h);
    } else {
        /* HOME (or any non-ROOM) intent: commit HOME scope. */
        rmaker_data_set_scope(RMAKER_DATA_SCOPE_HOME, h->id, h->name, NULL, NULL);
        paint_view_section();
    }
}

static void on_room_row_clicked(lv_event_t *e)
{
    /* user_data packs (home_idx << 16) | room_idx — keeps the row stateless. */
    intptr_t packed = (intptr_t)lv_event_get_user_data(e);
    size_t   home_idx = (size_t)((packed >> 16) & 0xFFFF);
    size_t   room_idx = (size_t)(packed        & 0xFFFF);
    if (home_idx >= s_homes_cache_count) return;
    const rmaker_home_t *h = &s_homes_cache[home_idx];
    if (room_idx >= h->rooms_count) return;
    const rmaker_room_t *r = &h->rooms[room_idx];

    close_view_modal();
    rmaker_data_set_scope(RMAKER_DATA_SCOPE_ROOM, h->id, h->name, r->id, r->name);
    paint_view_section();
}

static void open_home_picker_modal(void)
{
    if (s_view_modal) close_view_modal();
    lv_obj_t *card = make_modal_card("Pick Home");
    /* Scroll container for home rows. */
    lv_obj_t *list = lv_obj_create(card);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(list, 1);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    if (s_homes_cache_count == 0) {
        lv_obj_t *p = lv_label_create(list);
        lv_label_set_text(p, "Loading homes...");
        lv_obj_set_style_text_color(p, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(p, &lv_font_montserrat_32, 0);
    } else {
        for (size_t i = 0; i < s_homes_cache_count; i++) {
            make_modal_list_row(list, s_homes_cache[i].name,
                                on_home_row_clicked, (void *)(intptr_t)i);
        }
    }
}

static void open_room_picker_modal(const rmaker_home_t *home)
{
    if (s_view_modal) close_view_modal();
    char title[80];
    snprintf(title, sizeof(title), "Pick Room (%s)", home && home->name ? home->name : "?");
    lv_obj_t *card = make_modal_card(title);
    lv_obj_t *list = lv_obj_create(card);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(list, 1);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    if (!home || home->rooms_count == 0) {
        lv_obj_t *p = lv_label_create(list);
        lv_label_set_text(p, home ? "No rooms in this home" : "Pick a home first");
        lv_obj_set_style_text_color(p, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(p, &lv_font_montserrat_32, 0);
        return;
    }

    /* Compute home_idx within the cache for the click-handler payload. */
    size_t home_idx = 0;
    for (size_t i = 0; i < s_homes_cache_count; i++) {
        if (&s_homes_cache[i] == home) { home_idx = i; break; }
    }
    for (size_t i = 0; i < home->rooms_count; i++) {
        intptr_t packed = (intptr_t)((home_idx << 16) | i);
        make_modal_list_row(list, home->rooms[i].name,
                            on_room_row_clicked, (void *)packed);
    }
}

/* Click on one of the three scope buttons (All / Home / Room). The
 * scope-button tap is the user's authoritative statement of intent —
 * always re-prompt for a home, and never silently smear a previous
 * Room choice onto a fresh Home tap. */
static void on_view_scope_clicked(lv_event_t *e)
{
    intptr_t scope = (intptr_t)lv_event_get_user_data(e);
    /* Capture the new intent — overwrites any prior partial flow. */
    s_view_pending_intent = (rmaker_data_scope_t)scope;
    switch (scope) {
    case RMAKER_DATA_SCOPE_ALL_DEVICES:
        rmaker_data_set_scope(RMAKER_DATA_SCOPE_ALL_DEVICES, NULL, NULL, NULL, NULL);
        paint_view_section();
        s_view_pending_intent = RMAKER_DATA_SCOPE_ALL_DEVICES;  /* consumed */
        break;
    case RMAKER_DATA_SCOPE_HOME:
    case RMAKER_DATA_SCOPE_ROOM:
        /* Both scopes start with a Home pick. The Room flow continues
         * into a room picker after on_home_row_clicked sees intent==ROOM. */
        if (s_homes_cache_count == 0) request_homes_fetch();
        open_home_picker_modal();
        break;
    }
}

static void on_view_home_row_clicked(lv_event_t *e)
{
    (void)e;
    /* Tapping the Home row preserves the current scope — switching
     * homes inside HOME stays in HOME, inside ROOM stays in ROOM
     * (re-prompting for a room within the new home). */
    s_view_pending_intent = rmaker_data_get_scope();
    if (s_homes_cache_count == 0) request_homes_fetch();
    open_home_picker_modal();
}

static void on_view_room_row_clicked(lv_event_t *e)
{
    (void)e;
    /* Only visible in ROOM scope. Stay in ROOM. */
    s_view_pending_intent = RMAKER_DATA_SCOPE_ROOM;
    const char *home_id = rmaker_data_get_scope_home_id();
    const rmaker_home_t *h = find_home_by_id(home_id);
    open_room_picker_modal(h);
}

/* Build the View section. Mirrors the tile-size segmented row pattern
 * but with three scope buttons + two follow-up rows that are hidden
 * when the active scope doesn't need them. */
static void build_view_section(lv_obj_t *list)
{
    /* Row 1: scope segmented buttons. */
    lv_obj_t *row = make_row(list);
    add_row_label(row, "Devices view", 220);

    lv_obj_t *spacer = lv_obj_create(row);
    lv_obj_remove_style_all(spacer);
    lv_obj_set_height(spacer, 1);
    lv_obj_set_flex_grow(spacer, 1);

    static const char *labels[3] = { "All", "Home", "Room" };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *btn = lv_button_create(row);
        lv_obj_set_size(btn, 124, 64);
        lv_obj_set_style_radius(btn, 12, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_add_event_cb(btn, on_view_scope_clicked, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
        lv_obj_t *btn_lbl = lv_label_create(btn);
        lv_label_set_text(btn_lbl, labels[i]);
        lv_obj_set_style_text_color(btn_lbl, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(btn_lbl, &lv_font_montserrat_32, 0);
        lv_obj_center(btn_lbl);
        s_view_scope_btns[i] = btn;
    }

    /* Row 2: "Home: <name>"  — visible when scope is Home or Room. */
    s_view_home_row = make_row(list);
    add_row_label(s_view_home_row, "Home", 220);
    s_view_home_lbl = lv_label_create(s_view_home_row);
    lv_label_set_text(s_view_home_lbl, "—");
    lv_obj_set_flex_grow(s_view_home_lbl, 1);
    lv_obj_set_style_text_color(s_view_home_lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_view_home_lbl, &lv_font_montserrat_32, 0);
    lv_label_set_long_mode(s_view_home_lbl, LV_LABEL_LONG_DOT);
    lv_obj_t *home_chev = lv_label_create(s_view_home_row);
    lv_label_set_text(home_chev, ">");
    lv_obj_set_style_text_color(home_chev, UI_COLOR_HOME, 0);
    lv_obj_set_style_text_font(home_chev, &lv_font_montserrat_32, 0);
    lv_obj_add_flag(s_view_home_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_view_home_row, on_view_home_row_clicked,
                        LV_EVENT_CLICKED, NULL);

    /* Row 3: "Room: <name>" — visible only in Room scope. */
    s_view_room_row = make_row(list);
    add_row_label(s_view_room_row, "Room", 220);
    s_view_room_lbl = lv_label_create(s_view_room_row);
    lv_label_set_text(s_view_room_lbl, "—");
    lv_obj_set_flex_grow(s_view_room_lbl, 1);
    lv_obj_set_style_text_color(s_view_room_lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_view_room_lbl, &lv_font_montserrat_32, 0);
    lv_label_set_long_mode(s_view_room_lbl, LV_LABEL_LONG_DOT);
    lv_obj_t *room_chev = lv_label_create(s_view_room_row);
    lv_label_set_text(room_chev, ">");
    lv_obj_set_style_text_color(room_chev, UI_COLOR_HOME, 0);
    lv_obj_set_style_text_font(room_chev, &lv_font_montserrat_32, 0);
    lv_obj_add_flag(s_view_room_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_view_room_row, on_view_room_row_clicked,
                        LV_EVENT_CLICKED, NULL);

    paint_view_section();
    paint_space_counts();
}

/* Repaint the profile rows from the user_profile cache. Called initially
 * at screen build and on every refresh via user_profile_subscribe. */
static void profile_changed(void *user_data)
{
    (void)user_data;
    if (!s_profile_name_lbl || !lv_obj_is_valid(s_profile_name_lbl)) return;

    user_profile_snapshot_t p;
    user_profile_get(&p);

    if (p.valid && p.name && p.name[0]) {
        lv_label_set_text(s_profile_name_lbl, p.name);
    } else {
        lv_label_set_text(s_profile_name_lbl, "Signed in");
    }
    lv_obj_set_style_text_font(s_profile_name_lbl,
                               name_font(lv_label_get_text(s_profile_name_lbl)), 0);
    if (p.valid && p.user_name && p.user_name[0]) {
        lv_label_set_text(s_profile_user_lbl, p.user_name);
    } else {
        lv_label_set_text(s_profile_user_lbl, "Loading...");
    }
}

/* Wi-Fi reconfigure: clears Wi-Fi credentials and reboots into BLE
 * provisioning mode. The user picks a new network on the phone app. */
static void on_wifi_reconfig_confirmed(lv_event_t *e)
{
    lv_obj_t *overlay = (lv_obj_t *)lv_event_get_user_data(e);
    if (overlay) lv_obj_delete_async(overlay);
    ESP_LOGW(TAG, "Wi-Fi reconfigure confirmed — clearing creds, rebooting");
    /* 2 s before clear, 2 s before reboot — matches REPL `reset-to-factory` /
     * `wifi-prov` defaults so the user sees the toast first. */
    esp_rmaker_wifi_reset(2, 2);
}

/* Factory reset: clears Wi-Fi creds + the user-node mapping, reboots
 * into BLE provisioning. Phone app needs to re-claim. */
static void on_factory_reset_confirmed(lv_event_t *e)
{
    lv_obj_t *overlay = (lv_obj_t *)lv_event_get_user_data(e);
    if (overlay) lv_obj_delete_async(overlay);
    ESP_LOGW(TAG, "Factory reset confirmed — clearing all data, rebooting");
    esp_rmaker_factory_reset(2, 2);
}

static void on_modal_cancel(lv_event_t *e);

/* Modal: dim background overlay, centered card with title + body + two
 * buttons. action_cb runs on Confirm; Cancel just dismisses. */
static void show_confirm_modal(const char *title_text, const char *body_text,
                               const char *confirm_label, lv_event_cb_t action_cb)
{
    lv_obj_t *overlay = lv_obj_create(lv_layer_top());
    lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_70, 0);
    lv_obj_set_style_border_width(overlay, 0, 0);
    lv_obj_set_style_pad_all(overlay, 0, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);    /* swallow taps outside the card */
    lv_obj_center(overlay);

    lv_obj_t *card = lv_obj_create(overlay);
    lv_obj_set_size(card, 600, 320);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 24, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, UI_COLOR_BORDER_DIM, 0);
    lv_obj_set_style_pad_all(card, 32, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(card, 16, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title_lbl = lv_label_create(card);
    lv_label_set_text(title_lbl, title_text);
    lv_obj_set_style_text_color(title_lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title_lbl, &lv_font_montserrat_32, 0);

    lv_obj_t *body_lbl = lv_label_create(card);
    lv_label_set_text(body_lbl, body_text);
    lv_label_set_long_mode(body_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(body_lbl, LV_PCT(100));
    lv_obj_set_style_text_color(body_lbl, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(body_lbl, &lv_font_montserrat_24, 0);

    lv_obj_t *spacer = lv_obj_create(card);
    lv_obj_remove_style_all(spacer);
    lv_obj_set_height(spacer, 1);
    lv_obj_set_flex_grow(spacer, 1);

    lv_obj_t *btn_row = lv_obj_create(card);
    lv_obj_remove_style_all(btn_row);
    lv_obj_set_size(btn_row, LV_PCT(100), 64);
    lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn_row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btn_row, 16, 0);
    lv_obj_remove_flag(btn_row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *cancel = lv_button_create(btn_row);
    lv_obj_set_size(cancel, 160, 56);
    lv_obj_set_style_radius(cancel, 12, 0);
    lv_obj_set_style_bg_color(cancel, UI_COLOR_SURFACE_HI, 0);
    lv_obj_set_style_bg_opa(cancel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cancel, 1, 0);
    lv_obj_set_style_border_color(cancel, UI_COLOR_BORDER_DIM, 0);
    lv_obj_set_style_shadow_width(cancel, 0, 0);
    lv_obj_t *cancel_lbl = lv_label_create(cancel);
    lv_label_set_text(cancel_lbl, "Cancel");
    lv_obj_set_style_text_color(cancel_lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(cancel_lbl, &lv_font_montserrat_24, 0);
    lv_obj_center(cancel_lbl);
    /* Dismiss the whole overlay (and the card with it) on Cancel. */
    lv_obj_add_event_cb(cancel, on_modal_cancel, LV_EVENT_CLICKED, overlay);

    lv_obj_t *confirm = lv_button_create(btn_row);
    lv_obj_set_size(confirm, 200, 56);
    lv_obj_set_style_radius(confirm, 12, 0);
    lv_obj_set_style_bg_color(confirm, lv_color_hex(0xC53030), 0);  /* destructive red */
    lv_obj_set_style_bg_opa(confirm, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(confirm, 0, 0);
    lv_obj_set_style_shadow_width(confirm, 0, 0);
    lv_obj_t *confirm_lbl = lv_label_create(confirm);
    lv_label_set_text(confirm_lbl, confirm_label);
    lv_obj_set_style_text_color(confirm_lbl, lv_color_white(), 0);
    lv_obj_set_style_text_font(confirm_lbl, &lv_font_montserrat_24, 0);
    lv_obj_center(confirm_lbl);
    /* Pass the overlay as user_data so the confirm cb can dismiss it
     * before the reset call's 2 s countdown begins. */
    lv_obj_add_event_cb(confirm, action_cb, LV_EVENT_CLICKED, overlay);
}

/* Statement-expression GCC extension trip earlier — switch to a normal
 * named callback for cancel. */
static void on_modal_cancel(lv_event_t *e)
{
    lv_obj_t *overlay = (lv_obj_t *)lv_event_get_user_data(e);
    if (overlay) lv_obj_delete_async(overlay);
}

static void on_wifi_reconfig_clicked(lv_event_t *e)
{
    (void)e;
    show_confirm_modal(
        "Reconfigure Wi-Fi?",
        "The device will forget the current Wi-Fi network and restart in "
        "provisioning mode. Use the companion phone app to set up a new "
        "network. Cloud login is preserved.",
        "Reconfigure",
        on_wifi_reconfig_confirmed);
}

static void on_factory_reset_clicked(lv_event_t *e)
{
    (void)e;
    show_confirm_modal(
        "Factory reset?",
        "This will erase Wi-Fi credentials, unlink the device from your "
        "account, and delete any scenes and schedules stored on this "
        "device. You'll need to re-provision it from the companion phone app.",
        "Reset",
        on_factory_reset_confirmed);
}

// Repaint the Network row from the prov_panel cached state. Called
// initially at screen build and on every state change via
// ui_prov_panel_subscribe (so the user sees Wi-Fi loss / reconnect /
// sign-in transitions live without leaving the page).
static void net_status_changed(void)
{
    if (!s_screen || !lv_obj_is_valid(s_screen)) return;
    if (!s_net_ssid_lbl || !lv_obj_is_valid(s_net_ssid_lbl)) return;

    ui_net_status_t st;
    ui_prov_panel_get_status(&st);

    char buf[80];
    snprintf(buf, sizeof(buf), "SSID: %s", st.ssid[0] ? st.ssid : "(not connected)");
    lv_label_set_text(s_net_ssid_lbl, buf);

    snprintf(buf, sizeof(buf), "IP:   %s", st.ip[0] ? st.ip : "(none)");
    lv_label_set_text(s_net_ip_lbl, buf);

    lv_label_set_text(s_net_status_lbl, st.detail_text ? st.detail_text : "");
}

static void on_screen_deleted(lv_event_t *e)
{
    /* Stale-handler guard: with persistence disabled, two rapid
     * ui_show_settings() calls can leave a delete event from the old
     * screen pending — ignore unless it's actually our current one. */
    if (lv_event_get_target_obj(e) != s_screen) return;
    // Settings going away — drop our subscriptions so neither prov_panel
    // nor user_profile tries to repaint dead labels. The home screen's
    // user_profile subscription wins on next ui_show_home() (single-
    // subscriber model — overwrites).
    ui_prov_panel_unsubscribe(net_status_changed);
    user_profile_subscribe(NULL, NULL);
    s_screen           = NULL;
    s_brightness_lbl   = NULL;
    s_net_ssid_lbl     = NULL;
    s_net_ip_lbl       = NULL;
    s_net_status_lbl   = NULL;
    s_profile_name_lbl = NULL;
    s_profile_user_lbl = NULL;
    s_rooms_count_lbl  = NULL;
    s_devs_count_lbl   = NULL;
    s_ram_int_lbl      = NULL;
    s_ram_ext_lbl      = NULL;
    for (int i = 0; i < 3; i++) {
        s_dev_btns.btns[i] = NULL;
        s_scn_btns.btns[i] = NULL;
    }
    for (int i = 0; i < IDLE_PRESETS; i++) s_idle_btns[i] = NULL;

    /* View section + picker modal cleanup. The modal lives on
     * lv_layer_top so it survives the screen change unless we drop it
     * explicitly. */
    if (s_view_modal && lv_obj_is_valid(s_view_modal)) {
        lv_obj_delete_async(s_view_modal);
    }
    s_view_modal      = NULL;
    s_view_home_row   = NULL;
    s_view_room_row   = NULL;
    s_view_home_lbl   = NULL;
    s_view_room_lbl   = NULL;
    for (int i = 0; i < 3; i++) s_view_scope_btns[i] = NULL;
    s_view_pending_intent = RMAKER_DATA_SCOPE_ALL_DEVICES;
    if (s_homes_cache) {
        rmaker_home_array_free(s_homes_cache, s_homes_cache_count);
        s_homes_cache       = NULL;
        s_homes_cache_count = 0;
    }
}

// Section row: dark surface, fixed 96 px tall, flex-row content.
static lv_obj_t *make_row(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 120);
    lv_obj_set_style_bg_color(row, UI_COLOR_HOME_FILL, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 16, 0);
    lv_obj_set_style_border_color(row, UI_COLOR_HOME_BORDER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_pad_hor(row, 24, 0);
    lv_obj_set_style_pad_ver(row, 16, 0);
    lv_obj_set_style_pad_column(row, 16, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
    return row;
}

static void add_row_label(lv_obj_t *row, const char *text, int width)
{
    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, text);
    lv_obj_set_width(l, width < 280 ? 280 : width);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_32, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
}

/* Rooms are the Home group's child rooms, plus any top-level group that
 * is not itself a Home. Devices are the nodes in that Home group, which
 * every provisioned device joins, minus this controller. */
static void paint_space_counts(void)
{
    size_t rooms = 0;
    size_t devs = 0;
    const char *self = esp_rmaker_get_node_id();
    for (size_t i = 0; i < s_homes_cache_count; i++) {
        const rmaker_home_t *h = &s_homes_cache[i];
        if (h->is_home) {
            rooms += h->rooms_count;
            for (size_t n = 0; n < h->node_ids_count; n++) {
                if (self && h->node_ids[n] && strcmp(h->node_ids[n], self) == 0) continue;
                devs++;
            }
        } else if (h->rooms_count == 0) {
            rooms++;
        }
    }
    if (s_rooms_count_lbl && lv_obj_is_valid(s_rooms_count_lbl)) {
        lv_label_set_text_fmt(s_rooms_count_lbl, "%u room%s",
                              (unsigned)rooms, rooms == 1 ? "" : "s");
    }
    if (s_devs_count_lbl && lv_obj_is_valid(s_devs_count_lbl)) {
        lv_label_set_text_fmt(s_devs_count_lbl, "%u device%s",
                              (unsigned)devs, devs == 1 ? "" : "s");
    }
}

static void on_rooms_row_clicked(lv_event_t *e)
{
    (void)e;
    ui_show_rooms();
}

static void on_devs_row_clicked(lv_event_t *e)
{
    (void)e;
    ui_show_device_admin();
}

static void make_nav_row(lv_obj_t *parent, const char *title, lv_obj_t **sub_out,
                         lv_event_cb_t cb)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 120);
    lv_obj_set_style_bg_color(row, UI_COLOR_HOME_FILL, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 16, 0);
    lv_obj_set_style_border_color(row, UI_COLOR_HOME_BORDER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_pad_hor(row, 24, 0);
    lv_obj_set_style_pad_ver(row, 16, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 16, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, NULL);

    add_row_label(row, title, 220);

    lv_obj_t *sub = lv_label_create(row);
    lv_label_set_text(sub, "");
    lv_obj_set_flex_grow(sub, 1);
    lv_obj_set_style_text_color(sub, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_32, 0);
    if (sub_out) *sub_out = sub;

    lv_obj_t *chev = lv_label_create(row);
    lv_label_set_text(chev, ">");
    lv_obj_set_style_text_color(chev, UI_COLOR_HOME, 0);
    lv_obj_set_style_text_font(chev, &lv_font_montserrat_32, 0);
}

static void build_settings(void)
{
    s_screen = lv_obj_create(NULL);
    ui_theme_apply_root(s_screen);
    ui_theme_add_accent_strip(s_screen, UI_COLOR_HOME);
    lv_obj_add_event_cb(s_screen, on_screen_deleted, LV_EVENT_DELETE, NULL);

    ui_status_bar_create(s_screen, "Home  >  Settings");

    lv_obj_t *back = ui_theme_make_back_btn(s_screen, on_back_clicked);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 0, 80);

    lv_obj_t *title = lv_label_create(s_screen);
    lv_label_set_text(title, "Settings");
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_32, 0);
    lv_obj_align_to(title, back, LV_ALIGN_OUT_RIGHT_MID, 24, 0);

    lv_obj_t *list = lv_obj_create(s_screen);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, LV_PCT(100), LV_PCT(70));
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(list, 16, 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    // ---- Profile ----
    // Name + login identifier from user_profile cache. Repainted live
    // via user_profile_subscribe.
    {
        lv_obj_t *row = lv_obj_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), 156);
        lv_obj_set_style_bg_color(row, UI_COLOR_HOME_FILL, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_border_color(row, UI_COLOR_HOME_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_pad_hor(row, 24, 0);
        lv_obj_set_style_pad_ver(row, 16, 0);
        lv_obj_set_style_pad_column(row, 16, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);

        add_row_label(row, "Profile", 220);

        lv_obj_t *col = lv_obj_create(row);
        lv_obj_remove_style_all(col);
        lv_obj_set_height(col, 112);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_row(col, 4, 0);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_CLICKABLE);

        s_profile_name_lbl = lv_label_create(col);
        lv_obj_set_style_text_color(s_profile_name_lbl, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(s_profile_name_lbl, &lv_font_montserrat_32, 0);
        lv_label_set_long_mode(s_profile_name_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(s_profile_name_lbl, LV_PCT(100));

        s_profile_user_lbl = lv_label_create(col);
        lv_obj_set_style_text_color(s_profile_user_lbl, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(s_profile_user_lbl, &lv_font_montserrat_24, 0);
        lv_label_set_long_mode(s_profile_user_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(s_profile_user_lbl, LV_PCT(100));

        profile_changed(NULL);
        user_profile_subscribe(profile_changed, NULL);
    }

    make_nav_row(list, "Rooms", &s_rooms_count_lbl, on_rooms_row_clicked);
    make_nav_row(list, "Devices", &s_devs_count_lbl, on_devs_row_clicked);
    paint_space_counts();

    // ---- Brightness ----
    {
        lv_obj_t *row = make_row(list);
        add_row_label(row, "Backlight", 220);

        int cur = app_brightness_get();

        lv_obj_t *slider = lv_slider_create(row);
        lv_obj_set_height(slider, 40);
        lv_obj_set_flex_grow(slider, 1);
        lv_slider_set_range(slider, 1, 100);
        lv_slider_set_value(slider, cur, LV_ANIM_OFF);
        ui_theme_style_gradient_slider(slider, UI_SLIDER_KIND_BRIGHTNESS);
        // Full-row drag target: the row is 120 px tall.
        lv_obj_set_ext_click_area(slider, 40);
        lv_obj_add_event_cb(slider, on_brightness_changed,
                            LV_EVENT_VALUE_CHANGED, NULL);
        lv_obj_add_event_cb(slider, on_brightness_released,
                            LV_EVENT_RELEASED, NULL);
        lv_obj_add_event_cb(slider, on_brightness_released,
                            LV_EVENT_PRESS_LOST, NULL);

        char buf[8];
        snprintf(buf, sizeof(buf), "%d%%", cur);
        s_brightness_lbl = lv_label_create(row);
        lv_label_set_text(s_brightness_lbl, buf);
        lv_obj_set_width(s_brightness_lbl, 110);
        lv_obj_set_style_text_color(s_brightness_lbl, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(s_brightness_lbl, &lv_font_montserrat_32, 0);
        lv_obj_set_style_text_align(s_brightness_lbl, LV_TEXT_ALIGN_RIGHT, 0);
    }

    // ---- Network ----
    // Live: subscribes to prov_panel state changes, repaints SSID / IP /
    // detail status when Wi-Fi or cloud transitions occur.
    {
        lv_obj_t *row = lv_obj_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), 200);
        lv_obj_set_style_bg_color(row, UI_COLOR_HOME_FILL, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_border_color(row, UI_COLOR_HOME_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_pad_hor(row, 24, 0);
        lv_obj_set_style_pad_ver(row, 16, 0);
        lv_obj_set_style_pad_column(row, 16, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);

        add_row_label(row, "Network", 220);

        lv_obj_t *col = lv_obj_create(row);
        lv_obj_remove_style_all(col);
        lv_obj_set_height(col, 156);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_row(col, 4, 0);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_CLICKABLE);

        s_net_ssid_lbl = lv_label_create(col);
        lv_label_set_long_mode(s_net_ssid_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(s_net_ssid_lbl, LV_PCT(100));
        lv_obj_set_style_text_color(s_net_ssid_lbl, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(s_net_ssid_lbl, &lv_font_montserrat_32, 0);

        s_net_ip_lbl = lv_label_create(col);
        lv_obj_set_style_text_color(s_net_ip_lbl, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(s_net_ip_lbl, &lv_font_montserrat_32, 0);

        s_net_status_lbl = lv_label_create(col);
        lv_label_set_long_mode(s_net_status_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(s_net_status_lbl, LV_PCT(100));
        lv_obj_set_style_text_color(s_net_status_lbl, UI_COLOR_HOME, 0);
        lv_obj_set_style_text_font(s_net_status_lbl, &lv_font_montserrat_32, 0);

        // Initial paint + live updates.
        net_status_changed();
        ui_prov_panel_subscribe(net_status_changed);
    }

    // ---- Display orientation ----
    // Round icon button instead of a switch — the rotate glyph (two
    // curved arrows) maps directly to "flip display", whereas a switch's
    // off/on doesn't tell the user *which* state means rotated.
    {
        lv_obj_t *row = make_row(list);
        add_row_label(row, "Flip display", 220);

        lv_obj_t *spacer = lv_obj_create(row);
        lv_obj_remove_style_all(spacer);
        lv_obj_set_height(spacer, 1);
        lv_obj_set_flex_grow(spacer, 1);

        lv_obj_t *btn = lv_button_create(row);
        lv_obj_set_size(btn, 64, 64);
        lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(btn, UI_COLOR_SURFACE_HI, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, UI_COLOR_BORDER_DIM, 0);
        lv_obj_set_style_pad_all(btn, 0, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_bg_color(btn, UI_COLOR_HOME_DIM, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(btn, UI_COLOR_HOME, LV_STATE_PRESSED);
        lv_obj_add_event_cb(btn, on_orientation_clicked, LV_EVENT_CLICKED, NULL);

        lv_obj_t *icon = lv_label_create(btn);
        lv_label_set_text(icon, ICON_ROTATE);
        lv_obj_set_style_text_color(icon, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(icon, UI_ICON_FONT_M, 0);
        lv_obj_center(icon);
    }

    // ---- Screen timeout ----
    // Four segmented buttons: Off / 30s / 1m / 5m. Persists to NVS;
    // applies immediately (the global LVGL timer in screen_idle uses the
    // new value on next tick).
    {
        lv_obj_t *row = make_row(list);
        add_row_label(row, "Screen timeout", 220);

        lv_obj_t *spacer = lv_obj_create(row);
        lv_obj_remove_style_all(spacer);
        lv_obj_set_height(spacer, 1);
        lv_obj_set_flex_grow(spacer, 1);

        static const char *labels[IDLE_PRESETS] = { "Off", "30s", "1m", "5m" };
        for (int i = 0; i < IDLE_PRESETS; i++) {
            lv_obj_t *btn = lv_button_create(row);
            lv_obj_set_size(btn, 120, 64);
            lv_obj_set_style_radius(btn, 12, 0);
            lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(btn, 1, 0);
            lv_obj_set_style_shadow_width(btn, 0, 0);
            lv_obj_add_event_cb(btn, on_idle_clicked, LV_EVENT_CLICKED,
                                (void *)(intptr_t)s_idle_values[i]);
            lv_obj_t *btn_lbl = lv_label_create(btn);
            lv_label_set_text(btn_lbl, labels[i]);
            lv_obj_set_style_text_color(btn_lbl, UI_COLOR_TEXT, 0);
            lv_obj_set_style_text_font(btn_lbl, &lv_font_montserrat_32, 0);
            lv_obj_center(btn_lbl);
            s_idle_btns[i] = btn;
        }
        paint_idle_btns();
    }

    // ---- Devices view scope ----
    // 3-segment scope picker (All / Home / Room) + chained Home / Room
    // selectors. Reflects rmaker_data scope; persisted to NVS.
    build_view_section(list);

    // ---- Devices grid (tile size) ----
    // Three segmented buttons (Small / Medium / Large). Selection persists
    // to NVS and takes effect the next time the Devices screen is opened.
    build_tile_size_row(list, "Devices grid", TILE_SCOPE_DEVICES, &s_dev_btns);

    // ---- Scenes grid (tile size) ----
    // Independent from Devices — scenes' colour-coded icons read well even
    // at smaller tile sizes, devices typically need more breathing room.
    build_tile_size_row(list, "Scenes grid",  TILE_SCOPE_SCENES,  &s_scn_btns);

    // ---- About / system ----
    {
        lv_obj_t *row = lv_obj_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        /* The settings list is a fixed-height flex column and will shrink
         * this row until the last lines clip. Floor it just above the
         * five 32px lines so the card does not grow a blank band. */
        lv_obj_set_style_min_height(row, 240, 0);
        lv_obj_set_style_bg_color(row, UI_COLOR_HOME_FILL, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_border_color(row, UI_COLOR_HOME_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_pad_hor(row, 24, 0);
        lv_obj_set_style_pad_ver(row, 16, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_column(row, 16, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        add_row_label(row, "System", 220);

        lv_obj_t *col = lv_obj_create(row);
        lv_obj_remove_style_all(col);
        lv_obj_set_height(col, LV_SIZE_CONTENT);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(col, 4, 0);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

        const esp_app_desc_t *desc = esp_app_get_description();
        const char *node_id = esp_rmaker_get_node_id();
        const char *tz = getenv("TZ");
        lv_obj_t *fw = lv_label_create(col);
        lv_label_set_text_fmt(fw, "Firmware: %s",
                              desc && desc->version[0] ? desc->version : "?");
        lv_obj_set_style_text_color(fw, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(fw, &lv_font_montserrat_32, 0);
        lv_obj_t *nid = lv_label_create(col);
        lv_label_set_long_mode(nid, LV_LABEL_LONG_DOT);
        lv_obj_set_width(nid, LV_PCT(100));
        lv_label_set_text_fmt(nid, "Node: %s", node_id ? node_id : "—");
        lv_obj_set_style_text_color(nid, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(nid, &lv_font_montserrat_32, 0);
        lv_obj_t *tzl = lv_label_create(col);
        lv_label_set_text_fmt(tzl, "Timezone: %s", tz && tz[0] ? tz : CONFIG_ESP_RMAKER_DEF_TIMEZONE);
        lv_obj_set_style_text_color(tzl, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(tzl, &lv_font_montserrat_32, 0);
        s_ram_int_lbl = lv_label_create(col);
        lv_obj_set_style_text_color(s_ram_int_lbl, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(s_ram_int_lbl, &lv_font_montserrat_32, 0);
        s_ram_ext_lbl = lv_label_create(col);
        lv_obj_set_style_text_color(s_ram_ext_lbl, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(s_ram_ext_lbl, &lv_font_montserrat_32, 0);
        paint_ram_labels();
    }

    // ---- Reset ----
    // Single row, two buttons: "Wi-Fi" (clears creds, restarts provisioning,
    // cloud login preserved) and "Factory" (wipes everything on this device).
    {
        lv_obj_t *row = make_row(list);
        add_row_label(row, "Reset", 220);

        lv_obj_t *spacer = lv_obj_create(row);
        lv_obj_remove_style_all(spacer);
        lv_obj_set_height(spacer, 1);
        lv_obj_set_flex_grow(spacer, 1);

        lv_obj_t *wifi_btn = lv_button_create(row);
        lv_obj_set_size(wifi_btn, 180, 64);
        lv_obj_set_style_radius(wifi_btn, 12, 0);
        lv_obj_set_style_bg_color(wifi_btn, UI_COLOR_SURFACE_HI, 0);
        lv_obj_set_style_bg_opa(wifi_btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(wifi_btn, 1, 0);
        lv_obj_set_style_border_color(wifi_btn, UI_COLOR_BORDER_DIM, 0);
        lv_obj_set_style_shadow_width(wifi_btn, 0, 0);
        lv_obj_add_event_cb(wifi_btn, on_wifi_reconfig_clicked, LV_EVENT_CLICKED, NULL);
        lv_obj_t *wifi_lbl = lv_label_create(wifi_btn);
        lv_label_set_text(wifi_lbl, "Wi-Fi");
        lv_obj_set_style_text_color(wifi_lbl, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(wifi_lbl, &lv_font_montserrat_32, 0);
        lv_obj_center(wifi_lbl);

        lv_obj_t *factory_btn = lv_button_create(row);
        lv_obj_set_size(factory_btn, 180, 64);
        lv_obj_set_style_radius(factory_btn, 12, 0);
        lv_obj_set_style_bg_color(factory_btn, lv_color_hex(0x4A1F1F), 0);  /* dim red */
        lv_obj_set_style_bg_opa(factory_btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(factory_btn, 1, 0);
        lv_obj_set_style_border_color(factory_btn, lv_color_hex(0xC53030), 0);
        lv_obj_set_style_shadow_width(factory_btn, 0, 0);
        lv_obj_add_event_cb(factory_btn, on_factory_reset_clicked, LV_EVENT_CLICKED, NULL);
        lv_obj_t *factory_lbl = lv_label_create(factory_btn);
        lv_label_set_text(factory_lbl, "Factory");
        lv_obj_set_style_text_color(factory_lbl, lv_color_hex(0xFF8A8A), 0);
        lv_obj_set_style_text_font(factory_lbl, &lv_font_montserrat_32, 0);
        lv_obj_center(factory_lbl);
    }

    ui_nav_mark_persistent(s_screen);
}

/* Free heap, refreshed each time Settings is shown. Internal is the
 * on-chip heap; external is PSRAM. */
static void paint_ram_labels(void)
{
    if (!s_ram_int_lbl || !lv_obj_is_valid(s_ram_int_lbl)) return;
    if (!s_ram_ext_lbl || !lv_obj_is_valid(s_ram_ext_lbl)) return;

    unsigned internal_kb = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    unsigned external_kb = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    lv_label_set_text_fmt(s_ram_int_lbl, "Internal RAM: %u KB", internal_kb);
    lv_label_set_text_fmt(s_ram_ext_lbl, "External RAM: %u KB", external_kb);
}

/* Reclaim subscriptions on every show: user_profile is single-subscriber
 * so another persistent screen (Home) takes over while Settings is in
 * the background; without re-subscribing, the profile labels would stop
 * updating. prov_panel is idempotent multi-subscriber, so the call is a
 * cheap no-op when we're already in the list. Also re-render the live
 * labels in case state changed while Settings was off-screen. */
static void refresh_settings(void)
{
    user_profile_subscribe(profile_changed, NULL);
    ui_prov_panel_subscribe(net_status_changed);
    profile_changed(NULL);
    net_status_changed();
    paint_space_counts();
    paint_ram_labels();
    adopt_settings_homes();
}

void ui_show_settings(void)
{
    bsp_display_lock(0);

    if (!s_screen) build_settings();
    refresh_settings();
    ui_nav_load(s_screen);

    bsp_display_unlock();
}
