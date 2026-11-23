/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Rooms and devices opened from Settings.
 *
 * Rooms lists every room (not the Home group) with how many devices sit
 * in it, and can create a room under the Home group.
 * Devices lists every node except this controller. Each row shows the
 * room and the power switch only. The detail page shows the room,
 * firmware, node id and name. The name can be edited. The node can
 * be moved into an existing room.
 */

#include "ui.h"
#include "ui_nav.h"
#include "ui_prefetch.h"
#include "screen_welcome.h"
#include "theme.h"
#include "icons.h"
#include "status_bar.h"
#include "device_style.h"
#include "rmaker_data.h"
#include "rmaker_group_model.h"
#include "rmaker_node_model.h"

#include "bsp/m5stack_tab5.h"
#include "esp_rmaker_core.h"
#include <cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LV_FONT_DECLARE(ui_font_name_32);

typedef struct {
    char  *id;
    char  *name;
    size_t devices;
} room_view_t;

typedef struct {
    char *node_id;
    char *device_name;
    char *device_type;
    char *display;
    char *room_id;
    char *room_name;
    char *fw;
    bool  online;
    bool  has_power;
    bool  on;
} dev_view_t;

static lv_obj_t *s_rooms_screen;
static lv_obj_t *s_rooms_list;
static lv_obj_t *s_rooms_sub;
static lv_obj_t *s_rooms_status;
static lv_obj_t *s_add_btn;
static lv_obj_t *s_name_modal;
static lv_obj_t *s_name_input;
static lv_obj_t *s_kb;
static uint32_t  s_rooms_epoch;
static bool      s_rooms_busy;

static lv_obj_t *s_devs_screen;
static lv_obj_t *s_devs_list;
static lv_obj_t *s_devs_sub;
static uint32_t  s_devs_epoch;

static lv_obj_t *s_info_screen;
static lv_obj_t *s_info_list;
static lv_obj_t *s_info_status;
static lv_obj_t *s_move_modal;
static lv_obj_t *s_rename_modal;
static lv_obj_t *s_rename_input;
static lv_obj_t *s_rename_kb;
static uint32_t  s_info_epoch;
static bool      s_info_busy;
static char     *s_info_node;
static char     *s_info_dev;
static char     *s_info_room_id;
static lv_obj_t *s_busy;
static lv_obj_t *s_notice;
/* Room add/delete keeps the spinner up until the homes list comes back. */
static bool      s_spin_homes;

static void show_busy(const char *text);
static void hide_busy(void);
static void show_notice(const char *text);

static rmaker_home_t *s_homes;
static size_t         s_homes_n;
static char          *s_home_id;
/* Last move the cloud list may not have caught up with yet. */
static char          *s_pending_node;
static char          *s_pending_room;
static room_view_t   *s_rooms;
static size_t         s_rooms_n;
static dev_view_t    *s_devs;
static size_t         s_devs_n;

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

static const lv_font_t *name_font(const char *s, const lv_font_t *ascii)
{
    return text_has_cjk(s) ? &ui_font_name_32 : ascii;
}

static bool node_is_self(const char *node_id)
{
    const char *self = esp_rmaker_get_node_id();
    return self && node_id && strcmp(node_id, self) == 0;
}

static void post_lvgl(lv_async_cb_t fn, void *arg)
{
    bsp_display_lock(0);
    lv_async_call(fn, arg);
    bsp_display_unlock();
}

static bool id_in_list(char **ids, size_t n, const char *id)
{
    if (!id) return false;
    for (size_t i = 0; i < n; i++) {
        if (ids[i] && strcmp(ids[i], id) == 0) return true;
    }
    return false;
}

static void room_list_add(char ***ids, size_t *count, const char *id)
{
    if (!ids || !count || !id || !id[0]) return;
    if (id_in_list(*ids, *count, id)) return;
    char *copy = strdup(id);
    if (!copy) return;
    char **next = realloc(*ids, (*count + 1) * sizeof(*next));
    if (!next) {
        free(copy);
        return;
    }
    next[*count] = copy;
    *ids = next;
    (*count)++;
}

static void room_list_remove(char ***ids, size_t *count, const char *id)
{
    if (!ids || !*ids || !count || !id) return;
    for (size_t i = 0; i < *count; i++) {
        if (!(*ids)[i] || strcmp((*ids)[i], id) != 0) continue;
        free((*ids)[i]);
        for (size_t j = i + 1; j < *count; j++) (*ids)[j - 1] = (*ids)[j];
        (*count)--;
        if (*count == 0) {
            free(*ids);
            *ids = NULL;
        }
        return;
    }
}

/* Move membership between rooms only. The node stays in the Home group. */
static void move_node_in_homes(rmaker_home_t *homes, size_t n,
                               const char *node_id, const char *room_id)
{
    if (!homes || !node_id || !room_id) return;
    for (size_t h = 0; h < n; h++) {
        rmaker_home_t *home = &homes[h];
        for (size_t r = 0; r < home->rooms_count; r++) {
            rmaker_room_t *room = &home->rooms[r];
            if (room->id && strcmp(room->id, room_id) == 0) {
                room_list_add(&room->node_ids, &room->node_ids_count, node_id);
            } else {
                room_list_remove(&room->node_ids, &room->node_ids_count, node_id);
            }
        }
        if (!home->is_home && home->rooms_count == 0 && home->id) {
            if (strcmp(home->id, room_id) == 0) {
                room_list_add(&home->node_ids, &home->node_ids_count, node_id);
            } else {
                room_list_remove(&home->node_ids, &home->node_ids_count, node_id);
            }
        }
    }
}

static bool homes_room_has_node(const rmaker_home_t *homes, size_t n,
                                const char *node_id, const char *room_id)
{
    if (!homes || !node_id || !room_id) return false;
    for (size_t h = 0; h < n; h++) {
        const rmaker_home_t *home = &homes[h];
        for (size_t r = 0; r < home->rooms_count; r++) {
            const rmaker_room_t *room = &home->rooms[r];
            if (room->id && strcmp(room->id, room_id) == 0 &&
                id_in_list(room->node_ids, room->node_ids_count, node_id)) {
                return true;
            }
        }
        if (!home->is_home && home->rooms_count == 0 && home->id &&
            strcmp(home->id, room_id) == 0 &&
            id_in_list(home->node_ids, home->node_ids_count, node_id)) {
            return true;
        }
    }
    return false;
}

static void set_pending_move(const char *node_id, const char *room_id)
{
    free(s_pending_node);
    free(s_pending_room);
    s_pending_node = node_id ? strdup(node_id) : NULL;
    s_pending_room = room_id ? strdup(room_id) : NULL;
}

/* Keep a just-finished move visible until a homes list actually contains it. */
static bool ensure_pending_membership(rmaker_home_t *homes, size_t n)
{
    if (!s_pending_node || !s_pending_room) return false;
    if (homes_room_has_node(homes, n, s_pending_node, s_pending_room)) return false;
    move_node_in_homes(homes, n, s_pending_node, s_pending_room);
    return true;
}

static void note_network_homes(const rmaker_home_t *homes, size_t n)
{
    if (!s_pending_node || !s_pending_room) return;
    if (!homes_room_has_node(homes, n, s_pending_node, s_pending_room)) return;
    free(s_pending_node);
    free(s_pending_room);
    s_pending_node = NULL;
    s_pending_room = NULL;
}

static void clear_rooms(void)
{
    for (size_t i = 0; i < s_rooms_n; i++) {
        free(s_rooms[i].id);
        free(s_rooms[i].name);
    }
    free(s_rooms);
    s_rooms = NULL;
    s_rooms_n = 0;
}

static void clear_devs(void)
{
    for (size_t i = 0; i < s_devs_n; i++) {
        free(s_devs[i].node_id);
        free(s_devs[i].device_name);
        free(s_devs[i].device_type);
        free(s_devs[i].display);
        free(s_devs[i].room_id);
        free(s_devs[i].room_name);
        free(s_devs[i].fw);
    }
    free(s_devs);
    s_devs = NULL;
    s_devs_n = 0;
}

static void remember_home_id(void)
{
    free(s_home_id);
    s_home_id = NULL;
    for (size_t i = 0; i < s_homes_n; i++) {
        if (s_homes[i].is_home && s_homes[i].id && s_homes[i].id[0]) {
            s_home_id = strdup(s_homes[i].id);
            return;
        }
    }
}

/* Device count for a room is the devices on its member nodes, skipping
 * this controller. Falls back to the node-id count before the node list
 * has arrived. */
static size_t devices_in(char **ids, size_t n)
{
    if (s_devs_n == 0) return n;
    size_t count = 0;
    for (size_t i = 0; i < s_devs_n; i++) {
        if (id_in_list(ids, n, s_devs[i].node_id)) count++;
    }
    return count;
}

static void rebuild_room_views(void)
{
    clear_rooms();
    size_t cap = 0;
    for (size_t h = 0; h < s_homes_n; h++) {
        cap += s_homes[h].is_home ? s_homes[h].rooms_count : (s_homes[h].rooms_count == 0 ? 1 : 0);
    }
    if (cap == 0) return;
    s_rooms = calloc(cap, sizeof(*s_rooms));
    if (!s_rooms) return;
    for (size_t h = 0; h < s_homes_n; h++) {
        rmaker_home_t *home = &s_homes[h];
        if (home->is_home) {
            for (size_t r = 0; r < home->rooms_count; r++) {
                room_view_t *v = &s_rooms[s_rooms_n++];
                v->id = home->rooms[r].id ? strdup(home->rooms[r].id) : NULL;
                v->name = strdup(home->rooms[r].name && home->rooms[r].name[0] ? home->rooms[r].name : "Room");
                v->devices = devices_in(home->rooms[r].node_ids, home->rooms[r].node_ids_count);
            }
        } else if (home->rooms_count == 0 && home->id) {
            room_view_t *v = &s_rooms[s_rooms_n++];
            v->id = strdup(home->id);
            v->name = strdup(home->name && home->name[0] ? home->name : "Room");
            v->devices = devices_in(home->node_ids, home->node_ids_count);
        }
    }
}

static const room_view_t *room_for_node(const char *node_id)
{
    for (size_t h = 0; h < s_homes_n; h++) {
        rmaker_home_t *home = &s_homes[h];
        for (size_t r = 0; r < home->rooms_count; r++) {
            if (id_in_list(home->rooms[r].node_ids, home->rooms[r].node_ids_count, node_id)) {
                for (size_t i = 0; i < s_rooms_n; i++) {
                    if (s_rooms[i].id && home->rooms[r].id && strcmp(s_rooms[i].id, home->rooms[r].id) == 0) {
                        return &s_rooms[i];
                    }
                }
            }
        }
        if (!home->is_home && home->rooms_count == 0 &&
            id_in_list(home->node_ids, home->node_ids_count, node_id)) {
            for (size_t i = 0; i < s_rooms_n; i++) {
                if (s_rooms[i].id && home->id && strcmp(s_rooms[i].id, home->id) == 0) return &s_rooms[i];
            }
        }
    }
    return NULL;
}

static bool param_power(const rmaker_device_t *dev, bool *on)
{
    for (size_t i = 0; i < dev->params_count; i++) {
        const rmaker_param_t *p = &dev->params[i];
        if (p->type && strcmp(p->type, "esp.param.power") == 0 && p->dtype == RMAKER_PARAM_BOOL) {
            *on = p->value.b;
            return true;
        }
    }
    return false;
}

static void rebuild_dev_views(const rmaker_node_t *nodes, size_t count)
{
    clear_devs();
    size_t total = 0;
    for (size_t i = 0; i < count; i++) {
        if (node_is_self(nodes[i].id)) continue;
        total += nodes[i].devices_count ? nodes[i].devices_count : 1;
    }
    if (total == 0) return;
    s_devs = calloc(total, sizeof(*s_devs));
    if (!s_devs) return;
    for (size_t i = 0; i < count; i++) {
        const rmaker_node_t *n = &nodes[i];
        if (node_is_self(n->id)) continue;
        const room_view_t *room = room_for_node(n->id);
        size_t ndev = n->devices_count ? n->devices_count : 1;
        for (size_t d = 0; d < ndev; d++) {
            dev_view_t *v = &s_devs[s_devs_n++];
            v->node_id = n->id ? strdup(n->id) : NULL;
            v->fw = n->fw_version ? strdup(n->fw_version) : NULL;
            v->online = n->online;
            v->room_id = (room && room->id) ? strdup(room->id) : NULL;
            v->room_name = (room && room->name) ? strdup(room->name) : strdup("Unassigned");
            if (d < n->devices_count) {
                const rmaker_device_t *dev = &n->devices[d];
                v->device_name = dev->name ? strdup(dev->name) : NULL;
                v->device_type = dev->type ? strdup(dev->type) : NULL;
                const char *shown = (dev->display_name && dev->display_name[0]) ? dev->display_name : dev->name;
                v->display = strdup(shown && shown[0] ? shown : "Device");
                v->has_power = param_power(dev, &v->on);
            } else {
                v->display = strdup(n->name && n->name[0] ? n->name : "Device");
            }
        }
    }
}

static lv_obj_t *make_card(lv_obj_t *parent, lv_event_cb_t cb, void *user)
{
    lv_obj_t *row = lv_button_create(parent);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 128);
    lv_obj_set_style_radius(row, 16, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_bg_color(row, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_hor(row, 20, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 16, 0);
    if (cb) lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user);
    return row;
}

static void add_texts(lv_obj_t *row, const char *title, const char *sub)
{
    lv_obj_t *col = lv_obj_create(row);
    lv_obj_remove_style_all(col);
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, 4, 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = lv_label_create(col);
    lv_label_set_text(t, title ? title : "");
    lv_obj_set_width(t, LV_PCT(100));
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(t, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(t, name_font(title, &lv_font_montserrat_32), 0);

    lv_obj_t *s = lv_label_create(col);
    lv_label_set_text(s, sub ? sub : "");
    lv_obj_set_width(s, LV_PCT(100));
    lv_label_set_long_mode(s, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(s, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(s, name_font(sub, &lv_font_montserrat_24), 0);
}

static void add_chevron(lv_obj_t *row)
{
    lv_obj_t *c = lv_label_create(row);
    lv_label_set_text(c, ">");
    lv_obj_set_style_text_color(c, UI_COLOR_TEXT_FAINT, 0);
    lv_obj_set_style_text_font(c, &lv_font_montserrat_32, 0);
}

#define ROOM_DELETE_W 148

typedef struct {
    uint32_t epoch;
    int stage; /* 0 create, 1 remove, 2 add, 3 clear room, 4 delete room */
    esp_err_t err;
    char *node_id;
    char *add_id;
    char *add_name;
    char *room_id;
    char *room_name;
    char **room_nodes;
    size_t room_node_n;
} job_msg_t;

static void free_job(job_msg_t *job);
static void queue_clear_room(job_msg_t *job);
static void queue_delete_room(job_msg_t *job);

static void room_members(const char *room_id, char ***ids, size_t *count)
{
    *ids = NULL;
    *count = 0;
    if (!room_id) return;
    for (size_t h = 0; h < s_homes_n; h++) {
        rmaker_home_t *home = &s_homes[h];
        if (home->is_home) {
            for (size_t r = 0; r < home->rooms_count; r++) {
                if (home->rooms[r].id && strcmp(home->rooms[r].id, room_id) == 0) {
                    *ids = home->rooms[r].node_ids;
                    *count = home->rooms[r].node_ids_count;
                    return;
                }
            }
        } else if (home->rooms_count == 0 && home->id && strcmp(home->id, room_id) == 0) {
            *ids = home->node_ids;
            *count = home->node_ids_count;
            return;
        }
    }
}

static void on_delete_room(lv_event_t *e)
{
    job_msg_t *src = lv_event_get_user_data(e);
    if (!src || !src->room_id || !src->room_id[0] || s_rooms_busy) return;
    job_msg_t *job = calloc(1, sizeof(*job));
    if (!job) return;
    job->epoch = s_rooms_epoch;
    job->room_id = strdup(src->room_id);
    job->room_name = strdup(src->room_name ? src->room_name : "Room");
    if (src->room_node_n && src->room_nodes) {
        job->room_nodes = calloc(src->room_node_n, sizeof(char *));
        if (job->room_nodes) {
            for (size_t i = 0; i < src->room_node_n; i++) {
                if (!src->room_nodes[i]) continue;
                job->room_nodes[job->room_node_n++] = strdup(src->room_nodes[i]);
            }
        }
    }
    if (!job->room_id) {
        free_job(job);
        return;
    }
    s_rooms_busy = true;
    show_busy("Deleting");
    if (job->room_node_n) {
        job->stage = 3;
        queue_clear_room(job);
    } else {
        job->stage = 4;
        queue_delete_room(job);
    }
}

static void on_delete_ctx_deleted(lv_event_t *e)
{
    free_job(lv_event_get_user_data(e));
}

static void on_swipe_sized(lv_event_t *e)
{
    lv_obj_t *swipe = lv_event_get_target(e);
    lv_obj_t *card = lv_obj_get_child(swipe, 0);
    int32_t w = lv_obj_get_content_width(swipe);
    if (card && w > 0 && lv_obj_get_width(card) != w) lv_obj_set_width(card, w);
}

static void make_room_row(const room_view_t *room)
{
    char sub[48];
    snprintf(sub, sizeof(sub), "%u device%s",
             (unsigned)room->devices, room->devices == 1 ? "" : "s");

    lv_obj_t *swipe = lv_obj_create(s_rooms_list);
    lv_obj_remove_style_all(swipe);
    lv_obj_set_width(swipe, LV_PCT(100));
    lv_obj_set_height(swipe, 128);
    lv_obj_set_style_radius(swipe, 16, 0);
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

    lv_obj_t *card = lv_obj_create(swipe);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_PCT(100));
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_hor(card, 20, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(card, 16, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *icon = lv_label_create(card);
    lv_label_set_text(icon, ICON_HOME);
    lv_obj_set_style_text_font(icon, UI_ICON_FONT_L, 0);
    lv_obj_set_style_text_color(icon, lv_color_hex(0xFFB443), 0);
    add_texts(card, room->name, sub);

    lv_obj_t *del = lv_button_create(swipe);
    lv_obj_set_size(del, ROOM_DELETE_W, LV_PCT(100));
    lv_obj_set_style_radius(del, 16, 0);
    lv_obj_set_style_bg_color(del, lv_color_hex(0xFF3B30), 0);
    lv_obj_set_style_bg_opa(del, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(del, 0, 0);
    lv_obj_t *dl = lv_label_create(del);
    lv_label_set_text(dl, "Delete");
    lv_obj_set_style_text_color(dl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(dl, &lv_font_montserrat_24, 0);
    lv_obj_center(dl);

    job_msg_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx) {
        ctx->room_id = strdup(room->id ? room->id : "");
        ctx->room_name = strdup(room->name ? room->name : "Room");
        char **ids = NULL;
        size_t n = 0;
        room_members(room->id, &ids, &n);
        if (n && ids) {
            ctx->room_nodes = calloc(n, sizeof(char *));
            if (ctx->room_nodes) {
                for (size_t i = 0; i < n; i++) {
                    if (!ids[i] || !ids[i][0] || node_is_self(ids[i])) continue;
                    ctx->room_nodes[ctx->room_node_n++] = strdup(ids[i]);
                }
            }
        }
        lv_obj_add_event_cb(del, on_delete_room, LV_EVENT_CLICKED, ctx);
        lv_obj_add_event_cb(del, on_delete_ctx_deleted, LV_EVENT_DELETE, ctx);
    }
}

static void render_rooms(void)
{
    if (!s_rooms_list || !lv_obj_is_valid(s_rooms_list)) return;
    lv_obj_clean(s_rooms_list);
    if (s_rooms_sub && lv_obj_is_valid(s_rooms_sub)) {
        lv_label_set_text_fmt(s_rooms_sub, "%u room%s",
                              (unsigned)s_rooms_n, s_rooms_n == 1 ? "" : "s");
    }
    if (s_rooms_n == 0) {
        lv_obj_t *empty = lv_label_create(s_rooms_list);
        lv_label_set_text(empty, "No rooms yet");
        lv_obj_set_style_text_color(empty, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(empty, &lv_font_montserrat_24, 0);
        return;
    }
    for (size_t i = 0; i < s_rooms_n; i++) make_room_row(&s_rooms[i]);
}

static void open_info(const dev_view_t *v);
static void on_dev_clicked(lv_event_t *e)
{
    size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= s_devs_n) return;
    open_info(&s_devs[idx]);
}

static void render_devs(void)
{
    if (!s_devs_list || !lv_obj_is_valid(s_devs_list)) return;
    lv_obj_clean(s_devs_list);
    if (s_devs_sub && lv_obj_is_valid(s_devs_sub)) {
        lv_label_set_text_fmt(s_devs_sub, "%u device%s",
                              (unsigned)s_devs_n, s_devs_n == 1 ? "" : "s");
    }
    if (s_devs_n == 0) {
        lv_obj_t *empty = lv_label_create(s_devs_list);
        lv_label_set_text(empty, "No devices");
        lv_obj_set_style_text_color(empty, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(empty, &lv_font_montserrat_24, 0);
        return;
    }
    for (size_t i = 0; i < s_devs_n; i++) {
        dev_view_t *v = &s_devs[i];
        const char *state = !v->online ? "Offline" : (v->has_power ? (v->on ? "On" : "Off") : "Online");
        char sub[96];
        snprintf(sub, sizeof(sub), "%s - %s", v->room_name ? v->room_name : "Unassigned", state);
        const char *icon = ICON_DEV_LIGHT;
        uint32_t raw = 0xFFB443;
        device_style_resolve(v->node_id, v->device_name, v->device_type, &icon, &raw);
        lv_obj_t *row = make_card(s_devs_list, on_dev_clicked, (void *)(uintptr_t)i);
        lv_obj_t *glyph = lv_label_create(row);
        lv_label_set_text(glyph, icon);
        lv_obj_set_style_text_font(glyph, UI_ICON_FONT_L, 0);
        lv_obj_set_style_text_color(glyph, lv_color_hex(raw), 0);
        add_texts(row, v->display, sub);
        add_chevron(row);
    }
}

typedef struct {
    uint32_t epoch;
    int which; /* 0 rooms, 1 devices */
    rmaker_home_t *homes;
    size_t count;
    esp_err_t err;
} homes_msg_t;

typedef struct {
    uint32_t epoch;
    int which; /* 0 rooms, 1 devices */
    rmaker_node_t *nodes;
    size_t count;
    esp_err_t err;
} nodes_msg_t;

static int s_homes_which;
static uint32_t s_homes_epoch_req;
static int s_nodes_which;
static uint32_t s_nodes_epoch_req;

static void assign_rooms(void)
{
    for (size_t i = 0; i < s_devs_n; i++) {
        const room_view_t *room = room_for_node(s_devs[i].node_id);
        free(s_devs[i].room_id);
        free(s_devs[i].room_name);
        s_devs[i].room_id = (room && room->id) ? strdup(room->id) : NULL;
        s_devs[i].room_name = (room && room->name) ? strdup(room->name) : strdup("Unassigned");
    }
}

static void paint_lists(void)
{
    if (s_rooms_screen && lv_obj_is_valid(s_rooms_screen)) render_rooms();
    if (s_devs_screen && lv_obj_is_valid(s_devs_screen)) render_devs();
}

static void on_homes_lvgl(void *arg)
{
    homes_msg_t *m = arg;
    bool rooms_ok = m->which == 0 && m->epoch == s_rooms_epoch && s_rooms_screen;
    bool devs_ok = m->which == 1 && m->epoch == s_devs_epoch && s_devs_screen;
    if ((rooms_ok || devs_ok) && m->err == ESP_OK) {
        if (s_homes) rmaker_home_array_free(s_homes, s_homes_n);
        s_homes = m->homes;
        s_homes_n = m->count;
        m->homes = NULL;
        note_network_homes(s_homes, s_homes_n);
        if (ensure_pending_membership(s_homes, s_homes_n)) {
            ui_homes_store(s_homes, s_homes_n);
        }
        remember_home_id();
        rebuild_room_views();
        assign_rooms();
        rebuild_room_views();
        paint_lists();
    }
    if (m->homes) rmaker_home_array_free(m->homes, m->count);
    bool settle = s_spin_homes && m->which == 0;
    free(m);
    if (settle) {
        s_spin_homes = false;
        s_rooms_busy = false;
        hide_busy();
    }
}

static void on_homes_worker(rmaker_home_t *homes, size_t count, esp_err_t err, void *user)
{
    (void)user;
    if (err == ESP_OK) ui_homes_store(homes, count);
    homes_msg_t *m = calloc(1, sizeof(*m));
    if (!m) {
        if (homes) rmaker_home_array_free(homes, count);
        return;
    }
    m->which = s_homes_which;
    m->epoch = s_homes_epoch_req;
    m->homes = homes;
    m->count = count;
    m->err = err;
    post_lvgl(on_homes_lvgl, m);
}

static void on_nodes_lvgl(void *arg)
{
    nodes_msg_t *m = arg;
    bool rooms_ok = m->which == 0 && m->epoch == s_rooms_epoch && s_rooms_screen;
    bool devs_ok = m->which == 1 && m->epoch == s_devs_epoch && s_devs_screen;
    if ((rooms_ok || devs_ok) && m->err == ESP_OK && m->nodes) {
        rebuild_room_views();
        rebuild_dev_views(m->nodes, m->count);
        rebuild_room_views();
        paint_lists();
    }
    if (m->nodes) rmaker_node_array_free(m->nodes, m->count);
    free(m);
}

static void on_nodes_worker(rmaker_node_t *nodes, size_t count, esp_err_t err, void *user)
{
    (void)user;
    nodes_msg_t *m = calloc(1, sizeof(*m));
    if (!m) {
        if (nodes) rmaker_node_array_free(nodes, count);
        return;
    }
    m->which = s_nodes_which;
    m->epoch = s_nodes_epoch_req;
    m->nodes = nodes;
    m->count = count;
    m->err = err;
    post_lvgl(on_nodes_lvgl, m);
}

static void request_homes(int which, uint32_t epoch)
{
    s_homes_which = which;
    s_homes_epoch_req = epoch;
    rmaker_data_request_homes_list_fetch(on_homes_worker, NULL);
}

static void request_nodes(int which, uint32_t epoch)
{
    s_nodes_which = which;
    s_nodes_epoch_req = epoch;
    rmaker_data_request_nodes_fetch(on_nodes_worker, NULL);
}

static void set_info_status(const char *text)
{
    if (s_info_status && lv_obj_is_valid(s_info_status)) {
        lv_label_set_text(s_info_status, text ? text : "");
    }
}

static void hide_busy(void)
{
    if (s_busy && lv_obj_is_valid(s_busy)) lv_obj_delete(s_busy);
    s_busy = NULL;
}

static void show_busy(const char *text)
{
    hide_busy();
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
    lv_obj_set_style_arc_color(spin, UI_COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_align(spin, LV_ALIGN_CENTER, 0, -16);

    lv_obj_t *lbl = lv_label_create(s_busy);
    lv_label_set_text(lbl, text ? text : "Refreshing");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 48);
    lv_obj_move_foreground(s_busy);
}

static void on_notice_ok(lv_event_t *e)
{
    lv_obj_t *overlay = lv_event_get_user_data(e);
    if (overlay && lv_obj_is_valid(overlay)) lv_obj_delete(overlay);
    if (overlay == s_notice) s_notice = NULL;
}

static void show_notice(const char *text)
{
    if (s_notice && lv_obj_is_valid(s_notice)) lv_obj_delete(s_notice);
    s_notice = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_notice);
    lv_obj_set_size(s_notice, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_notice, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_notice, LV_OPA_50, 0);
    lv_obj_add_flag(s_notice, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_notice, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = lv_obj_create(s_notice);
    lv_obj_set_size(card, 560, 220);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_pad_all(card, 28, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *body = lv_label_create(card);
    lv_label_set_text(body, text ? text : "");
    lv_obj_set_style_text_color(body, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(body, &lv_font_montserrat_24, 0);

    lv_obj_t *spacer = lv_obj_create(card);
    lv_obj_remove_style_all(spacer);
    lv_obj_set_height(spacer, 1);
    lv_obj_set_flex_grow(spacer, 1);

    lv_obj_t *btn_row = lv_obj_create(card);
    lv_obj_remove_style_all(btn_row);
    lv_obj_set_size(btn_row, LV_PCT(100), 56);
    lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn_row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(btn_row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *ok = lv_button_create(btn_row);
    lv_obj_set_size(ok, 160, 56);
    lv_obj_set_style_radius(ok, 12, 0);
    lv_obj_set_style_bg_color(ok, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_shadow_width(ok, 0, 0);
    lv_obj_add_event_cb(ok, on_notice_ok, LV_EVENT_CLICKED, s_notice);
    lv_obj_t *ol = lv_label_create(ok);
    lv_label_set_text(ol, "OK");
    lv_obj_set_style_text_font(ol, &lv_font_montserrat_24, 0);
    lv_obj_center(ol);
    lv_obj_move_foreground(s_notice);
}

static void refresh_after_job(void)
{
    if (s_rooms_screen && lv_obj_is_valid(s_rooms_screen)) request_homes(0, s_rooms_epoch);
    if (s_devs_screen && lv_obj_is_valid(s_devs_screen)) {
        request_homes(1, s_devs_epoch);
        request_nodes(1, s_devs_epoch);
    }
}

static void queue_operate(job_msg_t *job, const char *group_id, const char *group_name, const char *op);
static void queue_clear_room(job_msg_t *job);
static void queue_delete_room(job_msg_t *job);
static void fill_info(const dev_view_t *v);

static void free_job(job_msg_t *job)
{
    if (!job) return;
    free(job->node_id);
    free(job->add_id);
    free(job->add_name);
    free(job->room_id);
    free(job->room_name);
    for (size_t i = 0; i < job->room_node_n; i++) free(job->room_nodes[i]);
    free(job->room_nodes);
    free(job);
}

static void on_job_lvgl(void *arg)
{
    job_msg_t *job = arg;
    if (job->stage == 0) {
        if (job->epoch != s_rooms_epoch || !s_rooms_screen) {
            s_rooms_busy = false;
            s_spin_homes = false;
            hide_busy();
            free_job(job);
            return;
        }
        if (job->err == ESP_OK) {
            s_spin_homes = true;
            request_homes(0, s_rooms_epoch);
        } else {
            s_rooms_busy = false;
            hide_busy();
            show_notice("Couldn't add the room");
        }
        free_job(job);
        return;
    }

    if (job->stage == 3 || job->stage == 4) {
        if (job->epoch != s_rooms_epoch || !s_rooms_screen) {
            s_rooms_busy = false;
            s_spin_homes = false;
            hide_busy();
            free_job(job);
            return;
        }
        if (job->err != ESP_OK) {
            s_rooms_busy = false;
            hide_busy();
            show_notice("Couldn't delete the room");
            free_job(job);
            return;
        }
        if (job->stage == 3) {
            job->stage = 4;
            queue_delete_room(job);
            return;
        }
        s_spin_homes = true;
        request_homes(0, s_rooms_epoch);
        free_job(job);
        return;
    }

    /* Finish the remove-then-add chain even if the info page was left.
     * Dropping it here would take the node out of the old room and
     * never put it in the new one. */
    if (job->err == ESP_OK && job->stage == 1) {
        job->stage = 2;
        queue_operate(job, job->add_id, job->add_name, "add");
        return;
    }
    if (job->epoch != s_info_epoch || !s_info_screen ||
        !s_info_node || !job->node_id || strcmp(s_info_node, job->node_id) != 0) {
        s_info_busy = false;
        hide_busy();
        free_job(job);
        return;
    }
    if (job->err != ESP_OK) {
        s_info_busy = false;
        hide_busy();
        show_notice("Move failed");
        free_job(job);
        return;
    }
    s_info_busy = false;
    hide_busy();
    show_notice("Move succeeded");
    free(s_info_room_id);
    s_info_room_id = job->add_id ? strdup(job->add_id) : NULL;
    /* The devices page rebuilds from the shared homes cache on Back.
     * Patch that cache now so the row shows the new room before the
     * next list fetch returns. */
    set_pending_move(job->node_id, job->add_id);
    if (!s_homes) {
        rmaker_home_t *homes = NULL;
        size_t hn = 0;
        if (ui_homes_copy(&homes, &hn)) {
            s_homes = homes;
            s_homes_n = hn;
        }
    }
    move_node_in_homes(s_homes, s_homes_n, job->node_id, job->add_id);
    if (s_homes) ui_homes_store(s_homes, s_homes_n);
    rebuild_room_views();
    assign_rooms();
    rebuild_room_views();
    for (size_t i = 0; i < s_devs_n; i++) {
        if (!s_devs[i].node_id || strcmp(s_devs[i].node_id, job->node_id) != 0) continue;
        if (!s_info_dev || (s_devs[i].device_name && s_info_dev &&
                            strcmp(s_devs[i].device_name, s_info_dev) == 0)) {
            fill_info(&s_devs[i]);
        }
    }
    paint_lists();
    refresh_after_job();
    free_job(job);
}

static void on_job_worker(esp_err_t err, const char *response, void *user)
{
    (void)response;
    job_msg_t *job = user;
    job->err = err;
    post_lvgl(on_job_lvgl, job);
}

static void queue_operate(job_msg_t *job, const char *group_id, const char *group_name, const char *op)
{
    cJSON *body = cJSON_CreateObject();
    cJSON *nodes = NULL;
    if (!body ||
        !cJSON_AddStringToObject(body, "operation", op) ||
        !cJSON_AddStringToObject(body, "group_name", group_name ? group_name : "") ||
        !(nodes = cJSON_AddArrayToObject(body, "nodes")) ||
        !cJSON_AddItemToArray(nodes, cJSON_CreateString(job->node_id ? job->node_id : ""))) {
        cJSON_Delete(body);
        job->err = ESP_ERR_NO_MEM;
        post_lvgl(on_job_lvgl, job);
        return;
    }
    char *text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!text) {
        job->err = ESP_ERR_NO_MEM;
        post_lvgl(on_job_lvgl, job);
        return;
    }
    rmaker_data_request_group_job(RMAKER_GROUP_JOB_OPERATE, group_id, text, on_job_worker, job);
    free(text);
}

static void queue_clear_room(job_msg_t *job)
{
    cJSON *body = cJSON_CreateObject();
    cJSON *nodes = NULL;
    if (!body ||
        !cJSON_AddStringToObject(body, "operation", "remove") ||
        !cJSON_AddStringToObject(body, "group_name", job->room_name ? job->room_name : "") ||
        !(nodes = cJSON_AddArrayToObject(body, "nodes"))) {
        cJSON_Delete(body);
        job->err = ESP_ERR_NO_MEM;
        post_lvgl(on_job_lvgl, job);
        return;
    }
    for (size_t i = 0; i < job->room_node_n; i++) {
        if (!job->room_nodes[i] || !job->room_nodes[i][0]) continue;
        if (!cJSON_AddItemToArray(nodes, cJSON_CreateString(job->room_nodes[i]))) {
            cJSON_Delete(body);
            job->err = ESP_ERR_NO_MEM;
            post_lvgl(on_job_lvgl, job);
            return;
        }
    }
    if (cJSON_GetArraySize(nodes) == 0) {
        cJSON_Delete(body);
        job->stage = 4;
        queue_delete_room(job);
        return;
    }
    char *text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!text) {
        job->err = ESP_ERR_NO_MEM;
        post_lvgl(on_job_lvgl, job);
        return;
    }
    rmaker_data_request_group_job(RMAKER_GROUP_JOB_OPERATE, job->room_id, text, on_job_worker, job);
    free(text);
}

static void queue_delete_room(job_msg_t *job)
{
    rmaker_data_request_group_job(RMAKER_GROUP_JOB_DELETE, job->room_id, NULL, on_job_worker, job);
}

static void close_name_modal(void)
{
    if (s_kb && lv_obj_is_valid(s_kb)) lv_obj_delete(s_kb);
    if (s_name_modal && lv_obj_is_valid(s_name_modal)) lv_obj_delete(s_name_modal);
    s_kb = NULL;
    s_name_modal = NULL;
    s_name_input = NULL;
}

static void on_add_cancel(lv_event_t *e)
{
    (void)e;
    close_name_modal();
}

static void on_add_ok(lv_event_t *e)
{
    (void)e;
    const char *name = s_name_input ? lv_textarea_get_text(s_name_input) : NULL;
    if (!name || !name[0]) {
        show_notice("Enter a room name");
        return;
    }
    if (!s_home_id) {
        show_notice("No Home group to add a room to");
        close_name_modal();
        return;
    }
    cJSON *body = cJSON_CreateObject();
    if (!body ||
        !cJSON_AddStringToObject(body, "group_name", name) ||
        !cJSON_AddStringToObject(body, "parent_group_id", s_home_id) ||
        !cJSON_AddStringToObject(body, "type", "room") ||
        !cJSON_AddBoolToObject(body, "mutually_exclusive", true)) {
        cJSON_Delete(body);
        show_notice("Couldn't add the room");
        return;
    }
    char *text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    close_name_modal();
    if (!text) return;
    job_msg_t *job = calloc(1, sizeof(*job));
    if (!job) {
        free(text);
        return;
    }
    job->epoch = s_rooms_epoch;
    job->stage = 0;
    s_rooms_busy = true;
    show_busy("Adding");
    rmaker_data_request_group_job(RMAKER_GROUP_JOB_CREATE, NULL, text, on_job_worker, job);
    free(text);
}

static void on_add_room(lv_event_t *e)
{
    (void)e;
    if (s_rooms_busy || s_name_modal) return;
    s_name_modal = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_name_modal, 720, 220);
    lv_obj_align(s_name_modal, LV_ALIGN_TOP_MID, 0, 24);
    lv_obj_set_style_bg_color(s_name_modal, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_name_modal, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_name_modal, 20, 0);
    lv_obj_set_style_pad_all(s_name_modal, 20, 0);
    lv_obj_set_flex_flow(s_name_modal, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_name_modal, 12, 0);
    lv_obj_remove_flag(s_name_modal, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(s_name_modal);
    lv_label_set_text(title, "Room name");
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);

    s_name_input = lv_textarea_create(s_name_modal);
    lv_obj_set_width(s_name_input, LV_PCT(100));
    lv_textarea_set_one_line(s_name_input, true);
    lv_textarea_set_max_length(s_name_input, 48);
    lv_obj_set_style_text_font(s_name_input, &ui_font_name_32, 0);
    lv_obj_add_event_cb(s_name_input, on_add_ok, LV_EVENT_READY, NULL);

    lv_obj_t *row = lv_obj_create(s_name_modal);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 56);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);

    lv_obj_t *cancel = lv_button_create(row);
    lv_obj_set_size(cancel, 140, 48);
    lv_obj_set_style_bg_color(cancel, UI_COLOR_SURFACE_HI, 0);
    lv_obj_add_event_cb(cancel, on_add_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(cancel);
    lv_label_set_text(cl, "Cancel");
    lv_obj_set_style_text_font(cl, &lv_font_montserrat_20, 0);
    lv_obj_center(cl);

    lv_obj_t *ok = lv_button_create(row);
    lv_obj_set_size(ok, 140, 48);
    lv_obj_set_style_bg_color(ok, UI_COLOR_ACCENT, 0);
    lv_obj_add_event_cb(ok, on_add_ok, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ol = lv_label_create(ok);
    lv_label_set_text(ol, "Add");
    lv_obj_set_style_text_color(ol, lv_color_hex(0x0B0E14), 0);
    lv_obj_set_style_text_font(ol, &lv_font_montserrat_20, 0);
    lv_obj_center(ol);

    s_kb = lv_keyboard_create(lv_layer_top());
    lv_obj_set_size(s_kb, LV_PCT(100), 380);
    lv_obj_set_style_text_font(s_kb, &lv_font_montserrat_24, LV_PART_ITEMS);
    lv_keyboard_set_textarea(s_kb, s_name_input);
    lv_obj_align(s_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
}

static void on_rooms_deleted(lv_event_t *e)
{
    if (lv_event_get_target_obj(e) != s_rooms_screen) return;
    s_rooms_epoch++;
    if (s_rooms_busy) {
        s_rooms_busy = false;
        s_spin_homes = false;
        hide_busy();
    }
    close_name_modal();
    s_rooms_screen = NULL;
    s_rooms_list = NULL;
    s_rooms_sub = NULL;
    s_rooms_status = NULL;
    s_add_btn = NULL;
}

static void on_devs_deleted(lv_event_t *e)
{
    if (lv_event_get_target_obj(e) != s_devs_screen) return;
    s_devs_epoch++;
    s_devs_screen = NULL;
    s_devs_list = NULL;
    s_devs_sub = NULL;
}

static lv_obj_t *page_header(lv_obj_t *screen, const char *crumb, const char *title,
                             lv_obj_t **sub_out, lv_event_cb_t back)
{
    ui_status_bar_create(screen, crumb);
    lv_obj_t *btn = ui_theme_make_back_btn(screen, back);
    lv_obj_align(btn, LV_ALIGN_TOP_LEFT, 0, 72);
    lv_obj_t *t = lv_label_create(screen);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_color(t, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_32, 0);
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 180, 64);
    lv_obj_t *sub = lv_label_create(screen);
    lv_label_set_text(sub, "");
    lv_obj_set_style_text_color(sub, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_24, 0);
    lv_obj_align(sub, LV_ALIGN_TOP_LEFT, 180, 108);
    if (sub_out) *sub_out = sub;
    return sub;
}

static lv_obj_t *scroll_list(lv_obj_t *screen, int32_t y, int32_t h)
{
    lv_obj_t *list = lv_obj_create(screen);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, LV_PCT(100), h);
    lv_obj_align(list, LV_ALIGN_TOP_LEFT, 0, y);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 10, 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    return list;
}

static void on_rooms_back(lv_event_t *e);
static void on_devs_back(lv_event_t *e);

static void build_rooms(void)
{
    s_rooms_screen = lv_obj_create(NULL);
    ui_theme_apply_root(s_rooms_screen);
    ui_theme_add_accent_strip(s_rooms_screen, UI_COLOR_ACCENT);
    lv_obj_add_event_cb(s_rooms_screen, on_rooms_deleted, LV_EVENT_DELETE, NULL);
    page_header(s_rooms_screen, "Settings  >  Rooms", "Rooms", &s_rooms_sub, on_rooms_back);

    s_rooms_list = scroll_list(s_rooms_screen, 168, 360);
    s_rooms_status = lv_label_create(s_rooms_screen);
    lv_label_set_text(s_rooms_status, "");
    lv_obj_set_style_text_color(s_rooms_status, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(s_rooms_status, &lv_font_montserrat_24, 0);
    lv_obj_align(s_rooms_status, LV_ALIGN_BOTTOM_LEFT, 0, -84);

    s_add_btn = lv_button_create(s_rooms_screen);
    lv_obj_set_size(s_add_btn, LV_PCT(100), 72);
    lv_obj_align(s_add_btn, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_radius(s_add_btn, 16, 0);
    lv_obj_set_style_bg_color(s_add_btn, lv_color_hex(0xFFB443), 0);
    lv_obj_set_style_shadow_width(s_add_btn, 0, 0);
    lv_obj_add_event_cb(s_add_btn, on_add_room, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl = lv_label_create(s_add_btn);
    lv_label_set_text(lbl, "+  Add room");
    lv_obj_set_style_text_color(lbl, lv_color_hex(0x1A1206), 0);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_center(lbl);
}

static void on_rooms_back(lv_event_t *e)
{
    (void)e;
    close_name_modal();
    ui_show_settings();
}

static bool fill_from_cache(void)
{
    rmaker_home_t *homes = NULL;
    size_t hn = 0;
    if (!ui_homes_copy(&homes, &hn)) return false;
    rmaker_data_state_t st = rmaker_data_state();
    if (st != RMAKER_DATA_STATE_READY && st != RMAKER_DATA_STATE_ERROR) {
        rmaker_home_array_free(homes, hn);
        return false;
    }
    if (s_homes) rmaker_home_array_free(s_homes, s_homes_n);
    s_homes = homes;
    s_homes_n = hn;
    if (ensure_pending_membership(s_homes, s_homes_n)) {
        ui_homes_store(s_homes, s_homes_n);
    }
    remember_home_id();
    rmaker_data_lock();
    size_t nc = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&nc);
    rebuild_room_views();
    rebuild_dev_views(nodes, nc);
    rebuild_room_views();
    rmaker_data_unlock();
    paint_lists();
    return true;
}

void ui_manage_apply_prefetch(void)
{
    if (ui_welcome_is_active()) return;
    bool rooms = s_rooms_screen && lv_obj_is_valid(s_rooms_screen) &&
                 lv_screen_active() == s_rooms_screen;
    bool devs = s_devs_screen && lv_obj_is_valid(s_devs_screen) &&
                lv_screen_active() == s_devs_screen;
    if (rooms || devs) fill_from_cache();
}

void ui_show_rooms(void)
{
    bsp_display_lock(0);
    if (!s_rooms_screen || !lv_obj_is_valid(s_rooms_screen)) build_rooms();
    ui_nav_load(s_rooms_screen);
    fill_from_cache();
    bsp_display_unlock();
}

static void build_devs(void)
{
    s_devs_screen = lv_obj_create(NULL);
    ui_theme_apply_root(s_devs_screen);
    ui_theme_add_accent_strip(s_devs_screen, UI_COLOR_ACCENT);
    lv_obj_add_event_cb(s_devs_screen, on_devs_deleted, LV_EVENT_DELETE, NULL);
    page_header(s_devs_screen, "Settings  >  Devices", "Devices", &s_devs_sub, on_devs_back);
    s_devs_list = scroll_list(s_devs_screen, 168, 460);
}

static void on_devs_back(lv_event_t *e)
{
    (void)e;
    ui_show_settings();
}

void ui_show_device_admin(void)
{
    bsp_display_lock(0);
    if (!s_devs_screen || !lv_obj_is_valid(s_devs_screen)) build_devs();
    ui_nav_load(s_devs_screen);
    fill_from_cache();
    bsp_display_unlock();
}

/* ---- Device info ------------------------------------------------------ */

static void close_move_modal(void)
{
    if (s_move_modal && lv_obj_is_valid(s_move_modal)) lv_obj_delete(s_move_modal);
    s_move_modal = NULL;
}

static void on_move_pick(lv_event_t *e)
{
    size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    close_move_modal();
    if (s_info_busy || idx >= s_rooms_n || !s_info_node) return;
    if (s_info_room_id && s_rooms[idx].id && strcmp(s_info_room_id, s_rooms[idx].id) == 0) return;

    job_msg_t *job = calloc(1, sizeof(*job));
    if (!job) return;
    job->epoch = s_info_epoch;
    job->node_id = strdup(s_info_node);
    job->add_id = s_rooms[idx].id ? strdup(s_rooms[idx].id) : NULL;
    job->add_name = s_rooms[idx].name ? strdup(s_rooms[idx].name) : NULL;
    if (!job->node_id || !job->add_id) {
        free(job->node_id);
        free(job->add_id);
        free(job->add_name);
        free(job);
        return;
    }
    s_info_busy = true;
    set_info_status("");
    show_busy("Moving");
    if (s_info_room_id && s_info_room_id[0]) {
        const char *old_name = NULL;
        for (size_t i = 0; i < s_rooms_n; i++) {
            if (s_rooms[i].id && strcmp(s_rooms[i].id, s_info_room_id) == 0) {
                old_name = s_rooms[i].name;
                break;
            }
        }
        job->stage = 1;
        queue_operate(job, s_info_room_id, old_name, "remove");
    } else {
        job->stage = 2;
        queue_operate(job, job->add_id, job->add_name, "add");
    }
}

static void on_move_cancel(lv_event_t *e)
{
    (void)e;
    close_move_modal();
}

static void on_move_open(lv_event_t *e)
{
    (void)e;
    if (s_info_busy || s_move_modal) return;

    s_move_modal = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_move_modal, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_move_modal, lv_color_hex(0x05070C), 0);
    lv_obj_set_style_bg_opa(s_move_modal, LV_OPA_70, 0);
    lv_obj_set_style_border_width(s_move_modal, 0, 0);
    lv_obj_set_style_radius(s_move_modal, 0, 0);
    lv_obj_set_style_pad_all(s_move_modal, 0, 0);
    lv_obj_add_event_cb(s_move_modal, on_move_cancel, LV_EVENT_CLICKED, NULL);

    lv_obj_t *panel = lv_obj_create(s_move_modal);
    lv_obj_set_size(panel, 960, 560);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 24, 0);
    lv_obj_set_style_border_color(panel, UI_COLOR_BORDER, 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_pad_all(panel, 28, 0);
    lv_obj_set_style_pad_row(panel, 16, 0);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, "Move to room");
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_32, 0);

    lv_obj_t *hint = lv_label_create(panel);
    lv_label_set_text(hint, s_rooms_n ? "Tap a room" : "No rooms yet");
    lv_obj_set_style_text_color(hint, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_20, 0);

    lv_obj_t *grid = lv_obj_create(panel);
    lv_obj_remove_style_all(grid);
    lv_obj_set_width(grid, LV_PCT(100));
    lv_obj_set_flex_grow(grid, 1);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(grid, 16, 0);
    lv_obj_set_style_pad_row(grid, 16, 0);
    lv_obj_set_scroll_dir(grid, LV_DIR_VER);

    for (size_t i = 0; i < s_rooms_n; i++) {
        const char *room_name = s_rooms[i].name ? s_rooms[i].name : "Room";
        bool current = s_info_room_id && s_rooms[i].id && strcmp(s_info_room_id, s_rooms[i].id) == 0;
        lv_obj_t *tile = lv_button_create(grid);
        lv_obj_set_size(tile, 420, 148);
        lv_obj_set_style_radius(tile, 20, 0);
        lv_obj_set_style_shadow_width(tile, 0, 0);
        lv_obj_set_style_pad_all(tile, 20, 0);
        lv_obj_set_flex_flow(tile, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(tile, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(tile, 8, 0);
        lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(tile, current ? UI_COLOR_ACCENT_DIM : UI_COLOR_SURFACE_HI, 0);
        lv_obj_set_style_bg_color(tile, lv_color_hex(0x31405F), LV_STATE_PRESSED);
        lv_obj_set_style_border_width(tile, current ? 2 : 1, 0);
        lv_obj_set_style_border_color(tile, current ? UI_COLOR_ACCENT : UI_COLOR_BORDER, 0);
        lv_obj_set_style_border_color(tile, UI_COLOR_ACCENT, LV_STATE_PRESSED);
        lv_obj_set_style_border_width(tile, 2, LV_STATE_PRESSED);
        lv_obj_add_event_cb(tile, on_move_pick, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *name = lv_label_create(tile);
        lv_label_set_text(name, room_name);
        lv_obj_set_width(name, LV_PCT(100));
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(name, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(name, name_font(room_name, &lv_font_montserrat_32), 0);

        if (current) {
            lv_obj_t *cur = lv_label_create(tile);
            lv_label_set_text(cur, "Current");
            lv_obj_set_style_text_color(cur, UI_COLOR_ACCENT, 0);
            lv_obj_set_style_text_font(cur, &lv_font_montserrat_20, 0);
        }
    }

    lv_obj_t *cancel = lv_button_create(panel);
    lv_obj_set_size(cancel, LV_PCT(100), 72);
    lv_obj_set_style_radius(cancel, 16, 0);
    lv_obj_set_style_shadow_width(cancel, 0, 0);
    lv_obj_set_style_bg_color(cancel, UI_COLOR_SURFACE_HI, 0);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(0x31405F), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(cancel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(cancel, UI_COLOR_BORDER, 0);
    lv_obj_set_style_border_width(cancel, 1, 0);
    lv_obj_add_event_cb(cancel, on_move_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cancel_lbl = lv_label_create(cancel);
    lv_label_set_text(cancel_lbl, "Cancel");
    lv_obj_set_style_text_color(cancel_lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(cancel_lbl, &lv_font_montserrat_24, 0);
    lv_obj_center(cancel_lbl);
}

static void info_row(lv_obj_t *parent, const char *label, const char *value, bool cjk_value)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 96);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, UI_COLOR_BORDER, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 24, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, label);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_32, 0);

    lv_obj_t *v = lv_label_create(row);
    lv_label_set_text(v, (value && value[0]) ? value : "—");
    lv_obj_set_width(v, 0);
    lv_obj_set_flex_grow(v, 1);
    lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(v, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(v, (cjk_value && text_has_cjk(value)) ? &ui_font_name_32 : &lv_font_montserrat_32, 0);
}

static void close_rename_modal(void)
{
    if (s_rename_kb && lv_obj_is_valid(s_rename_kb)) lv_obj_delete(s_rename_kb);
    if (s_rename_modal && lv_obj_is_valid(s_rename_modal)) lv_obj_delete(s_rename_modal);
    s_rename_kb = NULL;
    s_rename_modal = NULL;
    s_rename_input = NULL;
}

static void trim_copy(char *dst, size_t n, const char *src)
{
    if (!dst || n == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src == ' ') src++;
    snprintf(dst, n, "%s", src);
    size_t len = strlen(dst);
    while (len && dst[len - 1] == ' ') dst[--len] = '\0';
}

static bool commit_device_name(const char *text)
{
    if (!s_info_node || !s_info_dev || !text || !text[0]) return false;
    char param[48];
    snprintf(param, sizeof(param), "Name");
    bool found = false;
    rmaker_data_lock();
    size_t count = 0;
    rmaker_node_t *nodes = (rmaker_node_t *)rmaker_data_nodes(&count);
    for (size_t i = 0; i < count; i++) {
        if (!nodes[i].id || strcmp(nodes[i].id, s_info_node) != 0) continue;
        for (size_t d = 0; d < nodes[i].devices_count; d++) {
            rmaker_device_t *dev = &nodes[i].devices[d];
            if (!dev->name || strcmp(dev->name, s_info_dev) != 0) continue;
            for (size_t p = 0; p < dev->params_count; p++) {
                rmaker_param_t *par = &dev->params[p];
                if (!par->type || strcmp(par->type, "esp.param.name") != 0 || !par->name) continue;
                snprintf(param, sizeof(param), "%s", par->name);
                found = true;
                if (par->dtype == RMAKER_PARAM_STRING) {
                    char *copy = strdup(text);
                    if (copy) {
                        free(par->value.s);
                        par->value.s = copy;
                    }
                }
            }
            if (found) rmaker_device_refresh_display_name(dev);
        }
    }
    rmaker_data_unlock();
    if (!found) return false;
    cJSON *js = cJSON_CreateString(text);
    char *printed = js ? cJSON_PrintUnformatted(js) : NULL;
    cJSON_Delete(js);
    if (!printed) return false;
    rmaker_data_set_param(s_info_node, s_info_dev, param, printed);
    free(printed);
    return true;
}

static void on_rename_cancel(lv_event_t *e)
{
    (void)e;
    close_rename_modal();
}

static void on_rename_save(lv_event_t *e)
{
    (void)e;
    const char *raw = s_rename_input ? lv_textarea_get_text(s_rename_input) : NULL;
    char name[32];
    trim_copy(name, sizeof(name), raw);
    if (!name[0]) {
        set_info_status("Enter a name");
        return;
    }
    if (!commit_device_name(name)) {
        set_info_status("Couldn't rename this device");
        close_rename_modal();
        return;
    }
    close_rename_modal();
    for (size_t i = 0; i < s_devs_n; i++) {
        dev_view_t *v = &s_devs[i];
        if (!s_info_node || !v->node_id || strcmp(v->node_id, s_info_node) != 0) continue;
        if (s_info_dev && v->device_name && strcmp(v->device_name, s_info_dev) != 0) continue;
        free(v->display);
        v->display = strdup(name);
        fill_info(v);
        break;
    }
    render_devs();
    set_info_status("Name saved");
}

static void on_rename_open(lv_event_t *e)
{
    (void)e;
    if (s_rename_modal || s_info_busy) return;
    const char *current = "";
    for (size_t i = 0; i < s_devs_n; i++) {
        dev_view_t *v = &s_devs[i];
        if (!s_info_node || !v->node_id || strcmp(v->node_id, s_info_node) != 0) continue;
        if (s_info_dev && v->device_name && strcmp(v->device_name, s_info_dev) != 0) continue;
        current = v->display ? v->display : "";
        break;
    }

    s_rename_modal = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_rename_modal, 720, 220);
    lv_obj_align(s_rename_modal, LV_ALIGN_TOP_MID, 0, 24);
    lv_obj_set_style_bg_color(s_rename_modal, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_rename_modal, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_rename_modal, 20, 0);
    lv_obj_set_style_pad_all(s_rename_modal, 20, 0);
    lv_obj_set_flex_flow(s_rename_modal, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_rename_modal, 12, 0);
    lv_obj_remove_flag(s_rename_modal, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(s_rename_modal);
    lv_label_set_text(title, "Device name");
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);

    s_rename_input = lv_textarea_create(s_rename_modal);
    lv_obj_set_width(s_rename_input, LV_PCT(100));
    lv_textarea_set_one_line(s_rename_input, true);
    lv_textarea_set_max_length(s_rename_input, 31);
    lv_textarea_set_text(s_rename_input, current);
    lv_obj_set_style_text_font(s_rename_input, &ui_font_name_32, 0);
    lv_obj_add_event_cb(s_rename_input, on_rename_save, LV_EVENT_READY, NULL);

    lv_obj_t *row = lv_obj_create(s_rename_modal);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 56);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);

    lv_obj_t *cancel = lv_button_create(row);
    lv_obj_set_size(cancel, 140, 48);
    lv_obj_set_style_bg_color(cancel, UI_COLOR_SURFACE_HI, 0);
    lv_obj_add_event_cb(cancel, on_rename_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(cancel);
    lv_label_set_text(cl, "Cancel");
    lv_obj_set_style_text_font(cl, &lv_font_montserrat_20, 0);
    lv_obj_center(cl);

    lv_obj_t *ok = lv_button_create(row);
    lv_obj_set_size(ok, 140, 48);
    lv_obj_set_style_bg_color(ok, UI_COLOR_ACCENT, 0);
    lv_obj_add_event_cb(ok, on_rename_save, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ol = lv_label_create(ok);
    lv_label_set_text(ol, "Save");
    lv_obj_set_style_text_color(ol, lv_color_hex(0x0B0E14), 0);
    lv_obj_set_style_text_font(ol, &lv_font_montserrat_20, 0);
    lv_obj_center(ol);

    s_rename_kb = lv_keyboard_create(lv_layer_top());
    lv_obj_set_size(s_rename_kb, LV_PCT(100), 380);
    lv_obj_set_style_text_font(s_rename_kb, &lv_font_montserrat_24, LV_PART_ITEMS);
    lv_keyboard_set_textarea(s_rename_kb, s_rename_input);
    lv_obj_align(s_rename_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
}

static void on_info_back(lv_event_t *e)
{
    (void)e;
    close_rename_modal();
    close_move_modal();
    ui_show_device_admin();
}

static void on_info_deleted(lv_event_t *e)
{
    if (lv_event_get_target_obj(e) != s_info_screen) return;
    s_info_epoch++;
    if (s_info_busy) {
        s_info_busy = false;
        hide_busy();
    }
    close_rename_modal();
    close_move_modal();
    s_info_screen = NULL;
    s_info_list = NULL;
    s_info_status = NULL;
}

static void fill_info(const dev_view_t *v)
{
    if (!s_info_list || !lv_obj_is_valid(s_info_list)) return;
    lv_obj_clean(s_info_list);
    lv_obj_t *card = lv_obj_create(s_info_list);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_pad_hor(card, 28, 0);
    lv_obj_set_style_pad_ver(card, 16, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *head = lv_label_create(card);
    lv_label_set_text(head, "Details");
    lv_obj_set_style_text_color(head, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(head, &lv_font_montserrat_32, 0);

    lv_obj_t *rule = lv_obj_create(card);
    lv_obj_remove_style_all(rule);
    lv_obj_set_width(rule, LV_PCT(100));
    lv_obj_set_height(rule, 1);
    lv_obj_set_style_bg_color(rule, UI_COLOR_BORDER, 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);
    lv_obj_set_style_margin_top(rule, 10, 0);
    lv_obj_set_style_margin_bottom(rule, 4, 0);

    info_row(card, "Room", v->room_name, true);
    info_row(card, "Firmware", v->fw, false);
    info_row(card, "Node ID", v->node_id, false);

    lv_obj_t *name_row = lv_obj_create(card);
    lv_obj_remove_style_all(name_row);
    lv_obj_set_width(name_row, LV_PCT(100));
    lv_obj_set_height(name_row, 96);
    lv_obj_set_style_border_side(name_row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(name_row, 1, 0);
    lv_obj_set_style_border_color(name_row, UI_COLOR_BORDER, 0);
    lv_obj_set_flex_flow(name_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(name_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(name_row, 24, 0);
    lv_obj_remove_flag(name_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(name_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(name_row, on_rename_open, LV_EVENT_CLICKED, NULL);

    lv_obj_t *name_l = lv_label_create(name_row);
    lv_label_set_text(name_l, "Name");
    lv_obj_set_style_text_color(name_l, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(name_l, &lv_font_montserrat_32, 0);

    lv_obj_t *name_v = lv_label_create(name_row);
    lv_label_set_text(name_v, (v->display && v->display[0]) ? v->display : "—");
    lv_obj_set_width(name_v, 0);
    lv_obj_set_flex_grow(name_v, 1);
    lv_label_set_long_mode(name_v, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(name_v, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(name_v, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(name_v, &ui_font_name_32, 0);

    lv_obj_t *edit = lv_label_create(name_row);
    lv_label_set_text(edit, "Edit");
    lv_obj_set_style_text_color(edit, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(edit, &lv_font_montserrat_24, 0);

    lv_obj_t *move = make_card(s_info_list, on_move_open, NULL);
    lv_obj_set_height(move, 140);
    lv_obj_set_style_bg_color(move, UI_COLOR_SURFACE_HI, 0);
    lv_obj_set_style_bg_color(move, lv_color_hex(0x31405F), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(move, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_border_width(move, 1, 0);
    add_texts(move, "Move to room", v->room_name);
    lv_obj_t *move_col = lv_obj_get_child(move, 0);
    if (move_col) {
        lv_obj_t *move_title = lv_obj_get_child(move_col, 0);
        lv_obj_t *move_sub = lv_obj_get_child(move_col, 1);
        if (move_title) {
            lv_obj_set_style_text_font(move_title, &lv_font_montserrat_32, 0);
        }
        if (move_sub) {
            lv_obj_set_style_text_font(move_sub, name_font(v->room_name, &lv_font_montserrat_32), 0);
        }
    }
    add_chevron(move);
    lv_obj_t *chev = lv_obj_get_child(move, 1);
    if (chev) lv_obj_set_style_text_font(chev, &lv_font_montserrat_32, 0);
}

static void open_info(const dev_view_t *v)
{
    free(s_info_node);
    free(s_info_dev);
    free(s_info_room_id);
    s_info_node = v->node_id ? strdup(v->node_id) : NULL;
    s_info_dev = v->device_name ? strdup(v->device_name) : NULL;
    s_info_room_id = v->room_id ? strdup(v->room_id) : NULL;
    s_info_busy = false;

    if (!s_info_screen || !lv_obj_is_valid(s_info_screen)) {
        s_info_screen = lv_obj_create(NULL);
        ui_theme_apply_root(s_info_screen);
        ui_theme_add_accent_strip(s_info_screen, UI_COLOR_ACCENT);
        lv_obj_add_event_cb(s_info_screen, on_info_deleted, LV_EVENT_DELETE, NULL);
        ui_status_bar_create(s_info_screen, "Devices  >  Device");
        lv_obj_t *back = ui_theme_make_back_btn(s_info_screen, on_info_back);
        lv_obj_align(back, LV_ALIGN_TOP_LEFT, 0, 72);
        lv_obj_t *t = lv_label_create(s_info_screen);
        lv_label_set_text(t, "Device");
        lv_obj_set_style_text_color(t, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(t, &lv_font_montserrat_32, 0);
        lv_obj_align(t, LV_ALIGN_TOP_LEFT, 180, 78);
        s_info_list = scroll_list(s_info_screen, 156, 500);
        s_info_status = lv_label_create(s_info_screen);
        lv_label_set_text(s_info_status, "");
        lv_obj_set_style_text_color(s_info_status, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(s_info_status, &lv_font_montserrat_24, 0);
        lv_obj_align(s_info_status, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    }
    fill_info(v);
    ui_nav_load(s_info_screen);
}
