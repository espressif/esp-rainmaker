#include "group_bar.h"

#include "theme.h"
#include "rmaker_data.h"
#include "rmaker_group_model.h"

#include "bsp/m5stack_tab5.h"
#include "cJSON.h"
#include "esp_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "ui_group_bar";

static lv_obj_t *s_title;
static lv_obj_t *s_note;
static lv_obj_t *s_sheet;
static lv_obj_t *s_sheet_list;
static lv_obj_t *s_sheet_note;
static lv_obj_t *s_name_modal;
static lv_obj_t *s_kb;
static lv_obj_t *s_ta;
static lv_obj_t *s_members;
static lv_obj_t *s_members_list;
static lv_obj_t *s_members_note;

static group_bar_apply_fn s_apply;
static void *s_apply_user;
static bool s_ignore_input;
static bool s_alive;
static bool s_busy;
static uint32_t s_epoch;

static char s_target_id[48];
static char s_target_name[40];
static char s_target_home_id[48];
static char s_target_home_name[40];
static bool s_target_is_room;

static rmaker_home_t *s_homes;
static size_t s_homes_count;

typedef struct {
    uint32_t epoch;
    int which;                 /* 1 create, 2 operate */
    bool add;
    char node_id[48];
    char created_name[40];
} job_user_t;

typedef struct {
    int kind;                  /* 0 all, 1 home, 2 room */
    char *home_id;
    char *home_name;
    char *room_id;
    char *room_name;
} pick_t;

typedef struct {
    char *node_id;
} mem_t;

static void set_note(lv_obj_t *lbl, const char *text)
{
    if (lbl && lv_obj_is_valid(lbl)) lv_label_set_text(lbl, text ? text : "");
}

void ui_group_bar_set_title(const char *name)
{
    if (!s_title || !lv_obj_is_valid(s_title)) return;
    char buf[80];
    snprintf(buf, sizeof(buf), "Group: %s", (name && name[0]) ? name : "All devices");
    lv_label_set_text(s_title, buf);
}

static lv_obj_t *make_btn(lv_obj_t *parent, const char *text, lv_event_cb_t cb, int w, bool accent)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, 48);
    lv_obj_set_style_bg_color(b, accent ? UI_COLOR_ACCENT : UI_COLOR_SURFACE, 0);
    lv_obj_set_style_text_color(b, accent ? lv_color_hex(0x0B0E14) : UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(b, &lv_font_montserrat_20, 0);
    lv_obj_set_style_radius(b, 12, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(l, accent ? lv_color_hex(0x0B0E14) : UI_COLOR_TEXT, 0);
    lv_obj_center(l);
    return b;
}

static void style_overlay(lv_obj_t *overlay)
{
    lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_50, 0);
    lv_obj_set_style_border_width(overlay, 0, 0);
    lv_obj_set_style_pad_all(overlay, 0, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
}

static lv_obj_t *make_card(lv_obj_t *parent, int w, int h)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, w, h);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, UI_COLOR_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_pad_all(card, 20, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(card, 10, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    return card;
}

static void post_lvgl(lv_async_cb_t fn, void *arg)
{
    bsp_display_lock(0);
    lv_async_call(fn, arg);
    bsp_display_unlock();
}

static bool name_ok(const char *s)
{
    if (!s || !s[0] || strlen(s) > 32) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20 || *p == '"' || *p == '\\') return false;
    }
    return true;
}

static void close_sheet(void)
{
    if (s_sheet) lv_obj_delete_async(s_sheet);
    s_sheet = NULL;
    s_sheet_list = NULL;
    s_sheet_note = NULL;
}

static void close_members(void)
{
    if (s_members) lv_obj_delete_async(s_members);
    s_members = NULL;
    s_members_list = NULL;
    s_members_note = NULL;
}

static void close_name_modal(void)
{
    if (s_kb) lv_obj_delete_async(s_kb);
    if (s_name_modal) lv_obj_delete_async(s_name_modal);
    s_kb = NULL;
    s_name_modal = NULL;
    s_ta = NULL;
}

static void on_close_sheet_clicked(lv_event_t *e)
{
    (void)e;
    close_sheet();
}

static void on_close_members_btn(lv_event_t *e)
{
    (void)e;
    close_members();
}

static void on_screen_deleted(lv_event_t *e)
{
    (void)e;
    s_alive = false;
    s_epoch++;
    s_busy = false;
    s_title = NULL;
    s_note = NULL;
    s_apply = NULL;
    close_name_modal();
    close_members();
    close_sheet();
    if (s_homes) {
        rmaker_home_array_free(s_homes, s_homes_count);
        s_homes = NULL;
        s_homes_count = 0;
    }
}

static void on_power(lv_event_t *e)
{
    if (s_ignore_input || !s_apply) return;
    bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    group_light_cmd_t cmd = {0};
    cmd.set_power = true;
    cmd.power = on;
    s_apply(&cmd, s_apply_user);
    set_note(s_note, on ? "Group on" : "Group off");
}

static void on_brightness(lv_event_t *e)
{
    (void)e;
    if (s_ignore_input || !s_apply) return;
    lv_obj_t *slider = lv_event_get_target(e);
    group_light_cmd_t cmd = {0};
    cmd.set_brightness = true;
    cmd.brightness_pct = (int)lv_slider_get_value(slider);
    s_apply(&cmd, s_apply_user);
    set_note(s_note, "Brightness sent");
}

static void on_overlay_clicked(lv_event_t *e)
{
    if (lv_event_get_target(e) != lv_event_get_current_target(e)) return;
    lv_obj_t *overlay = lv_event_get_target(e);
    if (overlay == s_sheet) close_sheet();
    else if (overlay == s_members) close_members();
    else if (overlay == s_name_modal) close_name_modal();
}

static void copy_scope_target(void)
{
    s_target_id[0] = '\0';
    s_target_name[0] = '\0';
    s_target_home_id[0] = '\0';
    s_target_home_name[0] = '\0';
    s_target_is_room = false;

    rmaker_data_lock();
    rmaker_data_scope_t scope = rmaker_data_get_scope();
    const char *home = rmaker_data_get_scope_home_id();
    const char *home_name = rmaker_data_get_scope_home_name();
    const char *room = rmaker_data_get_scope_room_id();
    const char *room_name = rmaker_data_get_scope_room_name();
    if (scope == RMAKER_DATA_SCOPE_ROOM && room && room[0]) {
        s_target_is_room = true;
        snprintf(s_target_id, sizeof(s_target_id), "%s", room);
        snprintf(s_target_name, sizeof(s_target_name), "%s", room_name ? room_name : "Room");
        if (home) snprintf(s_target_home_id, sizeof(s_target_home_id), "%s", home);
        if (home_name) snprintf(s_target_home_name, sizeof(s_target_home_name), "%s", home_name);
    } else if ((scope == RMAKER_DATA_SCOPE_HOME || scope == RMAKER_DATA_SCOPE_ROOM) &&
               home && home[0]) {
        snprintf(s_target_id, sizeof(s_target_id), "%s", home);
        snprintf(s_target_name, sizeof(s_target_name), "%s", home_name ? home_name : "Home");
        snprintf(s_target_home_id, sizeof(s_target_home_id), "%s", home);
        snprintf(s_target_home_name, sizeof(s_target_home_name), "%s", s_target_name);
    }
    rmaker_data_unlock();
}

static bool id_in(char **ids, size_t n, const char *id)
{
    if (!id) return false;
    for (size_t i = 0; i < n; i++) {
        if (ids[i] && strcmp(ids[i], id) == 0) return true;
    }
    return false;
}

static void current_membership(char ***ids, size_t *n)
{
    *ids = NULL;
    *n = 0;
    for (size_t i = 0; i < s_homes_count; i++) {
        rmaker_home_t *h = &s_homes[i];
        if (!s_target_is_room && h->id && strcmp(h->id, s_target_id) == 0) {
            *ids = h->node_ids;
            *n = h->node_ids_count;
            return;
        }
        for (size_t r = 0; r < h->rooms_count; r++) {
            if (h->rooms[r].id && strcmp(h->rooms[r].id, s_target_id) == 0) {
                *ids = h->rooms[r].node_ids;
                *n = h->rooms[r].node_ids_count;
                return;
            }
        }
    }
}

static void on_job_lvgl(void *arg);

static void on_job_done(esp_err_t err, const char *response, void *user)
{
    typedef struct {
        esp_err_t err;
        char *response;
        job_user_t *job;
    } res_t;
    res_t *r = calloc(1, sizeof(*r));
    if (!r) {
        free(user);
        return;
    }
    r->err = err;
    r->response = response ? strdup(response) : NULL;
    r->job = user;
    post_lvgl(on_job_lvgl, r);
}

static void revert_member(const char *node_id, bool checked)
{
    if (!s_members_list || !lv_obj_is_valid(s_members_list) || !node_id) return;
    uint32_t n = lv_obj_get_child_count(s_members_list);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *cb = lv_obj_get_child(s_members_list, i);
        mem_t *m = lv_obj_get_user_data(cb);
        if (!m || !m->node_id || strcmp(m->node_id, node_id) != 0) continue;
        s_ignore_input = true;
        if (checked) lv_obj_add_state(cb, LV_STATE_CHECKED);
        else lv_obj_remove_state(cb, LV_STATE_CHECKED);
        s_ignore_input = false;
        return;
    }
}

static char *parse_group_id(const char *response)
{
    if (!response) return NULL;
    cJSON *root = cJSON_Parse(response);
    if (!root) return NULL;
    cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "group_id");
    char *out = NULL;
    if (cJSON_IsString(id) && id->valuestring[0]) out = strdup(id->valuestring);
    cJSON_Delete(root);
    return out;
}

static void open_members(void);

static void on_job_lvgl(void *arg)
{
    typedef struct {
        esp_err_t err;
        char *response;
        job_user_t *job;
    } res_t;
    res_t *r = arg;
    s_busy = false;
    if (!r) return;
    job_user_t *job = r->job;
    bool drop = !s_alive || !job || job->epoch != s_epoch;
    if (!drop && r->err != ESP_OK) {
        ESP_LOGW(TAG, "group job failed 0x%x", (unsigned)r->err);
        set_note(s_sheet_note, "Could not update group");
        set_note(s_members_note, "Could not update group");
        if (job->which == 2) revert_member(job->node_id, !job->add);
    } else if (!drop && job->which == 1) {
        char *gid = parse_group_id(r->response);
        if (gid) {
            snprintf(s_target_id, sizeof(s_target_id), "%s", gid);
            snprintf(s_target_name, sizeof(s_target_name), "%s", job->created_name);
            snprintf(s_target_home_id, sizeof(s_target_home_id), "%s", gid);
            snprintf(s_target_home_name, sizeof(s_target_home_name), "%s", job->created_name);
            s_target_is_room = false;
            rmaker_data_set_scope(RMAKER_DATA_SCOPE_HOME, gid, job->created_name, NULL, NULL);
            ui_group_bar_set_title(job->created_name);
            free(gid);
            set_note(s_sheet_note, "Group created");
            open_members();
        } else {
            set_note(s_sheet_note, "Created. Open the list again to select it");
        }
    } else if (!drop) {
        set_note(s_members_note, job->add ? "Added" : "Removed");
    }
    free(r->response);
    free(job);
    free(r);
}

static void send_membership(const char *node_id, bool add)
{
    if (s_busy || !s_target_id[0] || !node_id) {
        set_note(s_members_note, s_busy ? "Busy" : "Pick a group first");
        return;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *nodes = cJSON_CreateArray();
    if (!root || !nodes) {
        cJSON_Delete(root);
        cJSON_Delete(nodes);
        return;
    }
    cJSON_AddStringToObject(root, "group_name", s_target_name[0] ? s_target_name : "Group");
    cJSON_AddStringToObject(root, "operation", add ? "add" : "remove");
    cJSON_AddItemToArray(nodes, cJSON_CreateString(node_id));
    cJSON_AddItemToObject(root, "nodes", nodes);
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return;

    job_user_t *job = calloc(1, sizeof(*job));
    if (!job) {
        free(text);
        return;
    }
    job->epoch = s_epoch;
    job->which = 2;
    job->add = add;
    snprintf(job->node_id, sizeof(job->node_id), "%s", node_id);
    s_busy = true;
    rmaker_data_request_group_job(RMAKER_GROUP_JOB_OPERATE, s_target_id, text, on_job_done, job);
    free(text);
}

static void on_mem_delete(lv_event_t *e)
{
    mem_t *m = lv_event_get_user_data(e);
    if (!m) m = lv_obj_get_user_data(lv_event_get_target(e));
    if (!m) return;
    free(m->node_id);
    free(m);
}

static void on_mem_toggle(lv_event_t *e)
{
    if (s_ignore_input) return;
    lv_obj_t *cb = lv_event_get_target(e);
    mem_t *m = lv_obj_get_user_data(cb);
    if (!m || !m->node_id) return;
    bool add = lv_obj_has_state(cb, LV_STATE_CHECKED);
    if (s_busy) {
        revert_member(m->node_id, !add);
        set_note(s_members_note, "Busy");
        return;
    }
    send_membership(m->node_id, add);
}

static void fill_members(const char **ids, const char **names, size_t count)
{
    if (!s_members_list || !lv_obj_is_valid(s_members_list)) return;
    lv_obj_clean(s_members_list);
    char **member_ids = NULL;
    size_t member_n = 0;
    current_membership(&member_ids, &member_n);

    size_t shown = count > 48 ? 48 : count;
    for (size_t i = 0; i < shown; i++) {
        if (!ids[i]) continue;
        mem_t *m = calloc(1, sizeof(*m));
        if (!m) continue;
        m->node_id = strdup(ids[i]);
        lv_obj_t *cb = lv_checkbox_create(s_members_list);
        lv_checkbox_set_text(cb, (names[i] && names[i][0]) ? names[i] : ids[i]);
        lv_obj_set_width(cb, LV_PCT(100));
        lv_obj_set_style_text_font(cb, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(cb, UI_COLOR_TEXT, 0);
        lv_obj_set_user_data(cb, m);
        lv_obj_add_event_cb(cb, on_mem_delete, LV_EVENT_DELETE, m);
        lv_obj_add_event_cb(cb, on_mem_toggle, LV_EVENT_VALUE_CHANGED, NULL);
        if (id_in(member_ids, member_n, ids[i])) {
            s_ignore_input = true;
            lv_obj_add_state(cb, LV_STATE_CHECKED);
            s_ignore_input = false;
        }
    }
    if (count == 0) set_note(s_members_note, "No devices");
    else if (count > shown) set_note(s_members_note, "Showing first 48 devices");
    else set_note(s_members_note, "Check a device to add it");
}

typedef struct {
    uint32_t epoch;
    char **ids;
    char **names;
    size_t count;
    esp_err_t err;
} nodes_res_t;

static void on_nodes_lvgl(void *arg)
{
    nodes_res_t *r = arg;
    if (!r) return;
    if (s_alive && r->epoch == s_epoch && r->err == ESP_OK) {
        fill_members((const char **)r->ids, (const char **)r->names, r->count);
    } else if (s_alive && r->epoch == s_epoch) {
        set_note(s_members_note, "Could not load devices");
    }
    for (size_t i = 0; i < r->count; i++) {
        free(r->ids[i]);
        free(r->names[i]);
    }
    free(r->ids);
    free(r->names);
    free(r);
}

static void on_nodes_fetched(rmaker_node_t *nodes, size_t count, esp_err_t err, void *user)
{
    (void)user;
    nodes_res_t *r = calloc(1, sizeof(*r));
    if (!r) {
        if (nodes) rmaker_node_array_free(nodes, count);
        return;
    }
    r->epoch = s_epoch;
    r->err = err;
    if (err == ESP_OK && count > 0) {
        r->ids = calloc(count, sizeof(char *));
        r->names = calloc(count, sizeof(char *));
        if (r->ids && r->names) {
            r->count = count;
            for (size_t i = 0; i < count; i++) {
                r->ids[i] = nodes[i].id ? strdup(nodes[i].id) : NULL;
                r->names[i] = nodes[i].name ? strdup(nodes[i].name) : NULL;
            }
        }
    }
    if (nodes) rmaker_node_array_free(nodes, count);
    post_lvgl(on_nodes_lvgl, r);
}

static void on_use_group(lv_event_t *e)
{
    (void)e;
    if (!s_target_id[0]) return;
    if (s_target_is_room) {
        rmaker_data_set_scope(RMAKER_DATA_SCOPE_ROOM,
                              s_target_home_id, s_target_home_name,
                              s_target_id, s_target_name);
    } else {
        rmaker_data_set_scope(RMAKER_DATA_SCOPE_HOME,
                              s_target_id, s_target_name, NULL, NULL);
    }
    ui_group_bar_set_title(s_target_name);
    close_members();
    close_sheet();
}

static void open_members(void)
{
    close_members();
    if (!s_target_id[0]) {
        set_note(s_sheet_note, "Pick a home first");
        return;
    }
    s_members = lv_obj_create(lv_layer_top());
    style_overlay(s_members);
    lv_obj_add_flag(s_members, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_members, on_overlay_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = make_card(s_members, 640, 520);
    lv_obj_t *title = lv_label_create(card);
    char buf[80];
    snprintf(buf, sizeof(buf), "Members: %.24s", s_target_name[0] ? s_target_name : "Group");
    lv_label_set_text(title, buf);
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);

    s_members_note = lv_label_create(card);
    lv_label_set_text(s_members_note, "Loading devices...");
    lv_obj_set_style_text_color(s_members_note, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(s_members_note, &lv_font_montserrat_20, 0);

    s_members_list = lv_obj_create(card);
    lv_obj_set_width(s_members_list, LV_PCT(100));
    lv_obj_set_flex_grow(s_members_list, 1);
    lv_obj_set_flex_flow(s_members_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_members_list, 8, 0);
    lv_obj_set_style_bg_opa(s_members_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_members_list, 0, 0);

    lv_obj_t *row = lv_obj_create(card);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 48);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);
    make_btn(row, "Use group", on_use_group, 160, true);
    make_btn(row, "Close", on_close_members_btn, 120, false);

    rmaker_data_request_nodes_fetch(on_nodes_fetched, NULL);
}

static void on_name_ok(lv_event_t *e)
{
    (void)e;
    if (!s_ta || !lv_obj_is_valid(s_ta)) return;
    const char *txt = lv_textarea_get_text(s_ta);
    if (!name_ok(txt)) {
        set_note(s_sheet_note, "Use letters, numbers, spaces");
        return;
    }
    if (s_busy) {
        set_note(s_sheet_note, "Busy");
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "group_name", txt);
    cJSON_AddStringToObject(root, "type", "home");
    cJSON_AddBoolToObject(root, "mutually_exclusive", true);
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return;

    job_user_t *job = calloc(1, sizeof(*job));
    if (!job) {
        free(text);
        return;
    }
    job->epoch = s_epoch;
    job->which = 1;
    snprintf(job->created_name, sizeof(job->created_name), "%s", txt);
    s_busy = true;
    set_note(s_sheet_note, "Creating...");
    rmaker_data_request_group_job(RMAKER_GROUP_JOB_CREATE, NULL, text, on_job_done, job);
    free(text);
    close_name_modal();
}

static void on_name_cancel(lv_event_t *e)
{
    (void)e;
    close_name_modal();
}

static void on_new_group(lv_event_t *e)
{
    (void)e;
    close_name_modal();
    s_name_modal = lv_obj_create(lv_layer_top());
    style_overlay(s_name_modal);
    lv_obj_add_flag(s_name_modal, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_name_modal, on_overlay_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = make_card(s_name_modal, 640, 220);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 24);

    lv_obj_t *title = lv_label_create(card);
    lv_label_set_text(title, "New group");
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);

    s_ta = lv_textarea_create(card);
    lv_obj_set_width(s_ta, LV_PCT(100));
    lv_textarea_set_one_line(s_ta, true);
    lv_textarea_set_max_length(s_ta, 32);
    lv_textarea_set_placeholder_text(s_ta, "Group name");
    lv_obj_set_style_text_font(s_ta, &lv_font_montserrat_24, 0);
    lv_obj_add_event_cb(s_ta, on_name_ok, LV_EVENT_READY, NULL);

    lv_obj_t *row = lv_obj_create(card);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 48);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);
    make_btn(row, "Cancel", on_name_cancel, 120, false);
    make_btn(row, "Create", on_name_ok, 140, true);

    s_kb = lv_keyboard_create(lv_layer_top());
    lv_obj_set_size(s_kb, LV_PCT(100), 380);
    lv_obj_set_style_text_font(s_kb, &lv_font_montserrat_24, LV_PART_ITEMS);
    lv_obj_align(s_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(s_kb, s_ta);
    lv_obj_add_event_cb(s_kb, on_name_cancel, LV_EVENT_CANCEL, NULL);
}

static void on_members_clicked(lv_event_t *e)
{
    (void)e;
    copy_scope_target();
    open_members();
}

static void on_pick_delete(lv_event_t *e)
{
    pick_t *p = lv_event_get_user_data(e);
    if (!p) return;
    free(p->home_id);
    free(p->home_name);
    free(p->room_id);
    free(p->room_name);
    free(p);
}

static void on_pick(lv_event_t *e)
{
    pick_t *p = lv_event_get_user_data(e);
    if (!p) return;
    if (p->kind == 0) {
        rmaker_data_set_scope(RMAKER_DATA_SCOPE_ALL_DEVICES, NULL, NULL, NULL, NULL);
        ui_group_bar_set_title("All devices");
    } else if (p->kind == 2) {
        rmaker_data_set_scope(RMAKER_DATA_SCOPE_ROOM, p->home_id, p->home_name, p->room_id, p->room_name);
        ui_group_bar_set_title(p->room_name ? p->room_name : "Room");
    } else {
        rmaker_data_set_scope(RMAKER_DATA_SCOPE_HOME, p->home_id, p->home_name, NULL, NULL);
        ui_group_bar_set_title(p->home_name ? p->home_name : "Home");
    }
    close_sheet();
}

static lv_obj_t *add_pick_row(const char *label, pick_t *pick)
{
    lv_obj_t *btn = lv_button_create(s_sheet_list);
    lv_obj_set_width(btn, LV_PCT(100));
    lv_obj_set_height(btn, 48);
    lv_obj_set_style_bg_color(btn, UI_COLOR_SURFACE_HI, 0);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_pick, LV_EVENT_CLICKED, pick);
    lv_obj_add_event_cb(btn, on_pick_delete, LV_EVENT_DELETE, pick);
    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, label ? label : "?");
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_width(l, 520);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 12, 0);
    return btn;
}

static pick_t *make_pick(int kind, const char *home_id, const char *home_name,
                         const char *room_id, const char *room_name)
{
    pick_t *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->kind = kind;
    if (home_id) p->home_id = strdup(home_id);
    if (home_name) p->home_name = strdup(home_name);
    if (room_id) p->room_id = strdup(room_id);
    if (room_name) p->room_name = strdup(room_name);
    return p;
}

static void fill_home_list(void)
{
    if (!s_sheet_list || !lv_obj_is_valid(s_sheet_list)) return;
    lv_obj_clean(s_sheet_list);
    add_pick_row("All devices", make_pick(0, NULL, NULL, NULL, NULL));
    for (size_t i = 0; i < s_homes_count; i++) {
        rmaker_home_t *h = &s_homes[i];
        char line[96];
        snprintf(line, sizeof(line), "Home: %s", h->name ? h->name : "?");
        add_pick_row(line, make_pick(1, h->id, h->name, NULL, NULL));
        for (size_t r = 0; r < h->rooms_count; r++) {
            snprintf(line, sizeof(line), "  Room: %s", h->rooms[r].name ? h->rooms[r].name : "?");
            add_pick_row(line, make_pick(2, h->id, h->name, h->rooms[r].id, h->rooms[r].name));
        }
    }
    if (s_homes_count == 0) set_note(s_sheet_note, "No homes yet. Create one.");
    else set_note(s_sheet_note, "Tap a home or room");
}

typedef struct {
    uint32_t epoch;
    rmaker_home_t *homes;
    size_t count;
    esp_err_t err;
} homes_res_t;

static void on_homes_lvgl(void *arg)
{
    homes_res_t *r = arg;
    if (!r) return;
    if (!s_alive || r->epoch != s_epoch) {
        if (r->homes) rmaker_home_array_free(r->homes, r->count);
        free(r);
        return;
    }
    if (s_homes) rmaker_home_array_free(s_homes, s_homes_count);
    s_homes = r->homes;
    s_homes_count = r->count;
    if (r->err != ESP_OK) set_note(s_sheet_note, "Could not load homes");
    else fill_home_list();
    free(r);
}

static void on_homes_fetched(rmaker_home_t *homes, size_t count, esp_err_t err, void *user)
{
    (void)user;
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

static void open_sheet(lv_event_t *e)
{
    (void)e;
    close_name_modal();
    close_members();
    close_sheet();

    s_sheet = lv_obj_create(lv_layer_top());
    style_overlay(s_sheet);
    lv_obj_add_flag(s_sheet, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_sheet, on_overlay_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = make_card(s_sheet, 680, 520);
    lv_obj_t *title = lv_label_create(card);
    lv_label_set_text(title, "Group");
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);

    s_sheet_note = lv_label_create(card);
    lv_label_set_text(s_sheet_note, "Loading homes...");
    lv_obj_set_style_text_color(s_sheet_note, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(s_sheet_note, &lv_font_montserrat_20, 0);

    s_sheet_list = lv_obj_create(card);
    lv_obj_set_width(s_sheet_list, LV_PCT(100));
    lv_obj_set_flex_grow(s_sheet_list, 1);
    lv_obj_set_flex_flow(s_sheet_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_sheet_list, 8, 0);
    lv_obj_set_style_bg_opa(s_sheet_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_sheet_list, 0, 0);

    lv_obj_t *row = lv_obj_create(card);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 48);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);
    make_btn(row, "New", on_new_group, 120, true);
    make_btn(row, "Members", on_members_clicked, 140, false);
    make_btn(row, "Close", on_close_sheet_clicked, 120, false);

    if (s_homes && s_homes_count) fill_home_list();
    rmaker_data_request_homes_list_fetch(on_homes_fetched, NULL);
}

void ui_group_bar_create(lv_obj_t *screen, group_bar_apply_fn apply, void *user)
{
    s_apply = apply;
    s_apply_user = user;
    s_alive = true;
    s_epoch++;

    lv_obj_add_event_cb(screen, on_screen_deleted, LV_EVENT_DELETE, NULL);

    lv_obj_t *bar = lv_obj_create(screen);
    lv_obj_set_size(bar, LV_PCT(100), 72);
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(bar, UI_COLOR_BG_TOP, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(bar, UI_COLOR_BORDER, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_radius(bar, 16, 0);
    lv_obj_set_style_pad_hor(bar, 12, 0);
    lv_obj_set_style_pad_ver(bar, 8, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(bar, 12, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    s_title = lv_label_create(bar);
    lv_label_set_text(s_title, "Group: All devices");
    lv_obj_set_style_text_color(s_title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_title, &lv_font_montserrat_20, 0);
    lv_obj_set_flex_grow(s_title, 1);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_title, 280);

    make_btn(bar, "Group", open_sheet, 110, true);

    s_note = lv_label_create(bar);
    lv_label_set_text(s_note, "All");
    lv_obj_set_style_text_color(s_note, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(s_note, &lv_font_montserrat_20, 0);

    lv_obj_t *sw = lv_switch_create(bar);
    lv_obj_set_size(sw, 56, 32);
    lv_obj_add_event_cb(sw, on_power, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *slider = lv_slider_create(bar);
    lv_obj_set_width(slider, 200);
    lv_slider_set_range(slider, 5, 100);
    lv_slider_set_value(slider, 50, LV_ANIM_OFF);
    lv_obj_add_event_cb(slider, on_brightness, LV_EVENT_RELEASED, NULL);
}
