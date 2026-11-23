#include "ui.h"
#include "ui_nav.h"
#include "theme.h"
#include "icons.h"
#include "status_bar.h"
#include "rmaker_data.h"
#include "app_node_ctrl.h"
#include "app_user_api_ready.h"
#include "bsp/m5stack_tab5.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_rmaker_core.h"
#include "cJSON.h"

LV_FONT_DECLARE(ui_font_name_32);

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include "esp_heap_caps.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "ui_sched_detail";

static char s_node_id[64];
static char s_sched_id[40];
static bool s_is_new;

static lv_obj_t *s_name;
static lv_obj_t *s_hour;
static lv_obj_t *s_min;
static lv_obj_t *s_day_btns[7];
static bool s_day_on[7];
static bool s_once;
static bool s_keep_enabled;
static lv_obj_t *s_power;
static lv_obj_t *s_enabled;
static lv_obj_t *s_device_lbl;
static lv_obj_t *s_pick_modal;
static lv_obj_t *s_kb;

static void close_kb(void)
{
    if (s_kb && lv_obj_is_valid(s_kb)) lv_obj_delete(s_kb);
    s_kb = NULL;
}

static void on_kb_done(lv_event_t *e)
{
    (void)e;
    close_kb();
}

static void open_kb(lv_event_t *e)
{
    (void)e;
    if (s_kb && lv_obj_is_valid(s_kb)) return;
    if (!s_name || !lv_obj_is_valid(s_name)) return;
    s_kb = lv_keyboard_create(lv_layer_top());
    /* Leave the time card's Save button uncovered. */
    lv_obj_set_size(s_kb, 760, 320);
    lv_obj_set_style_text_font(s_kb, &lv_font_montserrat_24, LV_PART_ITEMS);
    lv_keyboard_set_textarea(s_kb, s_name);
    lv_obj_align(s_kb, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_add_event_cb(s_kb, on_kb_done, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_kb, on_kb_done, LV_EVENT_CANCEL, NULL);
}

typedef struct {
    char node_id[64];
    char device[48]; /* API key, kept for the schedule action */
    char label[64];  /* name shown in the picker */
    bool on;
    bool saved_on;
} sched_dd_opt_t;

static sched_dd_opt_t *s_dd_opts;
static size_t s_dd_n;

static bool node_is_controller(const rmaker_node_t *node)
{
    if (!node) return true;
    const char *self = esp_rmaker_get_node_id();
    if (self && node->id && strcmp(node->id, self) == 0) return true;
    if (node->type && strcasestr(node->type, "controller")) return true;
    if (node->name && strcasestr(node->name, "controller")) return true;
    return false;
}

static void refresh_device_label(void)
{
    char text[192] = "No device";
    size_t used = 0;
    text[0] = '\0';
    if (s_dd_opts) {
        for (size_t i = 0; i < s_dd_n; i++) {
            if (!s_dd_opts[i].on || !s_dd_opts[i].label[0]) continue;
            size_t n = strlen(s_dd_opts[i].label);
            if (used && used + 2 < sizeof(text)) {
                text[used++] = ',';
                text[used++] = ' ';
                text[used] = '\0';
            }
            if (used + n >= sizeof(text)) break;
            memcpy(text + used, s_dd_opts[i].label, n + 1);
            used += n;
        }
    }
    if (!text[0]) snprintf(text, sizeof(text), "No device");
    if (s_device_lbl && lv_obj_is_valid(s_device_lbl)) {
        lv_label_set_text(s_device_lbl, text);
        lv_obj_set_style_text_font(s_device_lbl, &ui_font_name_32, 0);
        lv_obj_set_style_text_color(s_device_lbl,
                                    text[0] && strcmp(text, "No device") != 0
                                        ? UI_COLOR_TEXT : UI_COLOR_TEXT_DIM, 0);
    }
}

static bool any_device_on(void)
{
    for (size_t i = 0; i < s_dd_n; i++) {
        if (s_dd_opts[i].on) return true;
    }
    return false;
}

static int s_day_mask(void)
{
    int m = 0;
    for (int i = 0; i < 7; i++) {
        if (s_day_on[i]) {
            m |= (1 << i);
        }
    }
    if (m) return m;
    return s_once ? 0 : 127;
}

static void paint_day_btn(int i)
{
    if (i < 0 || i > 6 || !s_day_btns[i]) return;
    if (s_day_on[i]) {
        lv_obj_set_style_bg_color(s_day_btns[i], lv_color_hex(0x2F6FE4), 0);
        lv_obj_set_style_border_width(s_day_btns[i], 0, 0);
    } else {
        lv_obj_set_style_bg_color(s_day_btns[i], lv_color_hex(0x121722), 0);
        lv_obj_set_style_border_color(s_day_btns[i], UI_COLOR_BORDER, 0);
        lv_obj_set_style_border_width(s_day_btns[i], 1, 0);
    }
}

static void on_day_clicked(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    s_once = false;
    s_day_on[i] = !s_day_on[i];
    paint_day_btn(i);
}

static void on_clear_name(lv_event_t *e)
{
    (void)e;
    if (s_name && lv_obj_is_valid(s_name)) lv_textarea_set_text(s_name, "");
}

static void style_time_roller(lv_obj_t *roller)
{
    lv_obj_set_width(roller, 180);
    lv_obj_set_style_bg_opa(roller, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(roller, LV_OPA_TRANSP, LV_PART_SELECTED);
    lv_obj_set_style_border_width(roller, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(roller, 0, LV_PART_SELECTED);
    lv_obj_set_style_pad_all(roller, 0, LV_PART_SELECTED);
    lv_obj_set_style_text_color(roller, UI_COLOR_TEXT_DIM, LV_PART_MAIN);
    lv_obj_set_style_text_color(roller, UI_COLOR_TEXT, LV_PART_SELECTED);
    lv_obj_set_style_text_font(roller, &lv_font_montserrat_32, LV_PART_MAIN);
    lv_obj_set_style_text_font(roller, &lv_font_montserrat_32, LV_PART_SELECTED);
    lv_obj_set_style_text_line_space(roller, 16, LV_PART_MAIN);
    lv_obj_set_style_text_align(roller, LV_TEXT_ALIGN_CENTER, 0);
    lv_roller_set_visible_row_count(roller, 5);
    lv_obj_set_style_min_height(roller,
        (lv_font_get_line_height(&lv_font_montserrat_32) + 16) * 5, 0);
}

/* One payload for one node. Every selected device on that node shares
 * s_sched_id. Devices on other nodes get their own write with the same id. */
static char *build_node_payload(const char *operation, const char *node_id)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    cJSON *item = cJSON_CreateObject();
    if (!root || !arr || !item) {
        cJSON_Delete(root);
        return NULL;
    }
    cJSON_AddStringToObject(item, "id", s_sched_id);
    cJSON_AddStringToObject(item, "operation", operation);
    /* enable/disable/remove are id + operation. An edit ignores enabled. */
    bool id_only = strcmp(operation, "remove") == 0
        || strcmp(operation, "enable") == 0
        || strcmp(operation, "disable") == 0;
    if (!id_only) {
        const char *name = s_name ? lv_textarea_get_text(s_name) : "Schedule";
        cJSON_AddStringToObject(item, "name", name && name[0] ? name : "Schedule");
        bool enabled = s_enabled && lv_obj_is_valid(s_enabled)
            ? lv_obj_has_state(s_enabled, LV_STATE_CHECKED) : s_keep_enabled;
        cJSON_AddBoolToObject(item, "enabled", enabled);
        int hour = s_hour ? (int)lv_roller_get_selected(s_hour) : 8;
        int min = s_min ? (int)lv_roller_get_selected(s_min) : 0;
        cJSON *triggers = cJSON_CreateArray();
        cJSON *t = cJSON_CreateObject();
        cJSON_AddNumberToObject(t, "d", s_day_mask());
        cJSON_AddNumberToObject(t, "m", hour * 60 + min);
        cJSON_AddItemToArray(triggers, t);
        cJSON_AddItemToObject(item, "triggers", triggers);

        cJSON *action = cJSON_CreateObject();
        bool on = !s_power || lv_obj_has_state(s_power, LV_STATE_CHECKED);
        bool any = false;
        for (size_t i = 0; i < s_dd_n; i++) {
            if (!s_dd_opts[i].on || !s_dd_opts[i].device[0]) continue;
            if (!node_id || strcmp(s_dd_opts[i].node_id, node_id) != 0) continue;
            cJSON *dev_o = cJSON_CreateObject();
            cJSON_AddBoolToObject(dev_o, "Power", on);
            cJSON_AddItemToObject(action, s_dd_opts[i].device, dev_o);
            any = true;
        }
        if (!any || !action) {
            cJSON_Delete(action);
            cJSON_Delete(item);
            cJSON_Delete(arr);
            cJSON_Delete(root);
            return NULL;
        }
        cJSON_AddItemToObject(item, "action", action);
    }
    cJSON_AddItemToArray(arr, item);
    /* {"Schedule":{"Schedules":[ ...]}} — Schedule is the service,
     * Schedules is the array param inside it. */
    cJSON *schedule = cJSON_CreateObject();
    if (!schedule) {
        cJSON_Delete(arr);
        cJSON_Delete(root);
        return NULL;
    }
    cJSON_AddItemToObject(schedule, "Schedules", arr);
    cJSON_AddItemToObject(root, "Schedule", schedule);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

typedef struct {
    char *payload;
    char node_id[64];
    bool ok;
} sched_one_t;

typedef struct {
    sched_one_t *ones;
    size_t n;
} sched_batch_t;

static lv_obj_t *s_busy;
static bool s_write_delete;
static void show_form_error(const char *message);

static void hide_busy(void)
{
    if (s_busy && lv_obj_is_valid(s_busy)) lv_obj_delete(s_busy);
    s_busy = NULL;
}

static void show_busy(const char *text)
{
    lv_obj_t *scr = lv_screen_active();
    if (!scr) return;
    hide_busy();
    s_busy = lv_obj_create(scr);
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
    lv_obj_set_style_arc_color(spin, lv_color_hex(0x66BB6A), LV_PART_INDICATOR);
    lv_obj_align(spin, LV_ALIGN_CENTER, 0, -16);

    lv_obj_t *lbl = lv_label_create(s_busy);
    lv_label_set_text(lbl, text ? text : "Saving");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 48);
    lv_obj_move_foreground(s_busy);
}

static void send_done_async(void *arg)
{
    hide_busy();
    sched_batch_t *job = arg;
    bool all_ok = job && job->n > 0;
    if (job) {
        for (size_t i = 0; i < job->n; i++) {
            if (job->ones[i].ok && job->ones[i].payload) {
                ui_schedules_note_write(job->ones[i].node_id, job->ones[i].payload);
            } else {
                all_ok = false;
                ESP_LOGE(TAG, "schedule write failed on %s", job->ones[i].node_id);
            }
            free(job->ones[i].payload);
        }
        free(job->ones);
        free(job);
    }
    if (!all_ok) {
        show_form_error(s_write_delete ? "Couldn't delete the schedule."
                                        : "Couldn't save the schedule.");
        return;
    }
    ui_show_schedules();
}

/* One worker, stack in PSRAM. A fresh 12 KB internal stack for every Save
 * or Delete failed once the internal heap was fragmented, which logged
 * "schedule write not queued" and left enable/disable in the same state. */
static QueueHandle_t s_write_q;

static void write_worker(void *arg)
{
    (void)arg;
    for (;;) {
        sched_batch_t *job = NULL;
        if (xQueueReceive(s_write_q, &job, portMAX_DELAY) != pdTRUE || !job) continue;
        if (app_user_api_ensure_ready() == ESP_OK) {
            for (size_t i = 0; i < job->n; i++) {
                char *resp = NULL;
                esp_err_t err = app_node_ctrl_set_node_params(job->ones[i].node_id, job->ones[i].payload, &resp);
                job->ones[i].ok = (err == ESP_OK);
                ESP_LOGI(TAG, "setschedule %s: %s %s", job->ones[i].node_id,
                         esp_err_to_name(err), resp ? resp : "");
                free(resp);
            }
        }
        bsp_display_lock(0);
        lv_async_call(send_done_async, job);
        bsp_display_unlock();
    }
}

static bool ensure_write_worker(void)
{
    if (s_write_q) return true;
    s_write_q = xQueueCreate(2, sizeof(sched_batch_t *));
    if (!s_write_q) return false;
    /* PSRAM stack, same as the schedule fetch worker: needs
     * SPIRAM_XIP_FROM_PSRAM so flash/NVS writes keep the cache up. */
    if (xTaskCreatePinnedToCoreWithCaps(write_worker, "sched_wr", 20480, NULL, 4, NULL,
                                        tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "schedule worker failed, internal free %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        vQueueDelete(s_write_q);
        s_write_q = NULL;
        return false;
    }
    return true;
}

static bool queue_batch(sched_one_t *ones, size_t n)
{
    if (!n || !ones) {
        free(ones);
        return false;
    }
    sched_batch_t *job = calloc(1, sizeof(*job));
    if (!job) {
        for (size_t i = 0; i < n; i++) free(ones[i].payload);
        free(ones);
        return false;
    }
    job->ones = ones;
    job->n = n;
    if (!ensure_write_worker() || xQueueSend(s_write_q, &job, 0) != pdTRUE) {
        ESP_LOGE(TAG, "schedule worker queue failed n=%u", (unsigned)n);
        for (size_t i = 0; i < n; i++) free(ones[i].payload);
        free(ones);
        free(job);
        return false;
    }
    return true;
}

static bool push_one(sched_one_t **ones, size_t *n, size_t *cap, const char *node_id, char *payload)
{
    if (!payload || !node_id || !node_id[0]) {
        free(payload);
        return false;
    }
    if (*n >= *cap) {
        size_t nc = *cap ? *cap * 2 : 4;
        sched_one_t *grown = realloc(*ones, nc * sizeof(**ones));
        if (!grown) {
            free(payload);
            return false;
        }
        *ones = grown;
        *cap = nc;
    }
    memset(&(*ones)[*n], 0, sizeof((*ones)[*n]));
    snprintf((*ones)[*n].node_id, sizeof((*ones)[*n].node_id), "%s", node_id);
    (*ones)[*n].payload = payload;
    (*n)++;
    return true;
}

static bool node_in(char ids[][64], size_t n, const char *node_id, size_t *at)
{
    for (size_t i = 0; i < n; i++) {
        if (strcmp(ids[i], node_id) == 0) {
            if (at) *at = i;
            return true;
        }
    }
    return false;
}

static bool name_is_blank(const char *s)
{
    if (!s) return true;
    while (*s == ' ' || *s == '\t') s++;
    return *s == '\0';
}

static void on_name_error_ok(lv_event_t *e)
{
    lv_obj_t *overlay = lv_event_get_user_data(e);
    if (overlay && lv_obj_is_valid(overlay)) lv_obj_delete(overlay);
}

static void show_form_error(const char *message)
{
    lv_obj_t *overlay = lv_obj_create(lv_layer_top());
    lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_70, 0);
    lv_obj_set_style_border_width(overlay, 0, 0);
    lv_obj_set_style_pad_all(overlay, 0, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(overlay);

    lv_obj_t *card = lv_obj_create(overlay);
    lv_obj_set_size(card, 560, 240);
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

    lv_obj_t *title = lv_label_create(card);
    lv_label_set_text(title, "Schedule");
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_32, 0);

    lv_obj_t *body = lv_label_create(card);
    lv_label_set_text(body, message && message[0] ? message : "Couldn't save the schedule.");
    lv_obj_set_style_text_color(body, UI_COLOR_TEXT_DIM, 0);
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
    lv_obj_add_event_cb(ok, on_name_error_ok, LV_EVENT_CLICKED, overlay);
    lv_obj_t *ol = lv_label_create(ok);
    lv_label_set_text(ol, "OK");
    lv_obj_set_style_text_font(ol, &lv_font_montserrat_24, 0);
    lv_obj_center(ol);
}

static void on_save(lv_event_t *e)
{
    (void)e;
    close_kb();
    const char *name = s_name ? lv_textarea_get_text(s_name) : NULL;
    if (name_is_blank(name)) {
        show_form_error("Enter a schedule name.");
        return;
    }
    if (!any_device_on()) {
        ESP_LOGE(TAG, "no device to write schedule");
        show_form_error("Select a device.");
        return;
    }
    char prev[16][64];
    size_t pn = s_is_new ? 0 : ui_schedules_node_ids(s_sched_id, prev, 16);
    bool kept[16] = {0};
    sched_one_t *ones = NULL;
    size_t n = 0;
    size_t cap = 0;
    for (size_t i = 0; i < s_dd_n; i++) {
        if (!s_dd_opts[i].on) continue;
        bool seen = false;
        for (size_t j = 0; j < i; j++) {
            if (s_dd_opts[j].on && strcmp(s_dd_opts[j].node_id, s_dd_opts[i].node_id) == 0) {
                seen = true;
                break;
            }
        }
        if (seen) continue;
        size_t at = 0;
        bool existed = node_in(prev, pn, s_dd_opts[i].node_id, &at);
        if (existed && at < 16) kept[at] = true;
        const char *op = (!s_is_new && existed) ? "edit" : "add";
        char *payload = build_node_payload(op, s_dd_opts[i].node_id);
        if (!payload) {
            ESP_LOGE(TAG, "schedule payload failed node=%s", s_dd_opts[i].node_id);
        }
        if (!push_one(&ones, &n, &cap, s_dd_opts[i].node_id, payload)) {
            ESP_LOGE(TAG, "schedule target skipped node=%s", s_dd_opts[i].node_id);
        }
    }
    if (!s_is_new) {
        for (size_t p = 0; p < pn; p++) {
            if (kept[p]) continue;
            push_one(&ones, &n, &cap, prev[p], build_node_payload("remove", prev[p]));
        }
    }
    /* Add forces enabled, and edit ignores it. Send enable/disable after
     * the write when the switch is not what the device will keep. */
    bool want_enabled = s_enabled && lv_obj_is_valid(s_enabled)
        ? lv_obj_has_state(s_enabled, LV_STATE_CHECKED) : s_keep_enabled;
    bool need_flag = s_is_new ? !want_enabled : want_enabled != s_keep_enabled;
    if (need_flag) {
        const char *op = want_enabled ? "enable" : "disable";
        for (size_t i = 0; i < s_dd_n; i++) {
            if (!s_dd_opts[i].on) continue;
            bool seen = false;
            for (size_t j = 0; j < i; j++) {
                if (s_dd_opts[j].on && strcmp(s_dd_opts[j].node_id, s_dd_opts[i].node_id) == 0) {
                    seen = true;
                    break;
                }
            }
            if (seen) continue;
            push_one(&ones, &n, &cap, s_dd_opts[i].node_id,
                     build_node_payload(op, s_dd_opts[i].node_id));
        }
    }
    s_write_delete = false;
    show_busy("Saving");
    if (!queue_batch(ones, n)) {
        hide_busy();
        ESP_LOGE(TAG, "schedule write not queued");
        show_form_error("Couldn't save the schedule.");
        return;
    }
}

static void on_delete(lv_event_t *e)
{
    (void)e;
    close_kb();
    if (s_is_new) {
        ui_show_schedules();
        return;
    }
    char prev[16][64];
    size_t pn = ui_schedules_node_ids(s_sched_id, prev, 16);
    if (pn == 0 && s_node_id[0]) {
        snprintf(prev[0], sizeof(prev[0]), "%s", s_node_id);
        pn = 1;
    }
    if (pn == 0 || !s_sched_id[0]) {
        show_form_error("Couldn't delete the schedule.");
        return;
    }
    sched_one_t *ones = NULL;
    size_t n = 0;
    size_t cap = 0;
    for (size_t p = 0; p < pn; p++) {
        char *payload = build_node_payload("remove", prev[p]);
        if (!payload) {
            ESP_LOGE(TAG, "schedule remove payload failed node=%s", prev[p]);
        }
        push_one(&ones, &n, &cap, prev[p], payload);
    }
    ESP_LOGI(TAG, "delete schedule %s on %u node(s)", s_sched_id, (unsigned)n);
    s_write_delete = true;
    show_busy("Deleting");
    if (!queue_batch(ones, n)) {
        hide_busy();
        ESP_LOGE(TAG, "schedule delete not queued");
        show_form_error("Couldn't delete the schedule.");
        return;
    }
}

static void on_back(lv_event_t *e)
{
    (void)e;
    close_kb();
    ui_show_schedules();
}

static void close_device_picker(void)
{
    if (s_pick_modal && lv_obj_is_valid(s_pick_modal)) lv_obj_delete(s_pick_modal);
    s_pick_modal = NULL;
}

static void paint_pick_btn(lv_obj_t *btn, bool on)
{
    lv_obj_set_style_bg_color(btn, on ? UI_COLOR_ACCENT_DIM : UI_COLOR_SURFACE_HI, 0);
    lv_obj_set_style_border_width(btn, on ? 2 : 0, 0);
    lv_obj_set_style_border_color(btn, UI_COLOR_ACCENT, 0);
}

static void on_device_toggle(lv_event_t *e)
{
    size_t i = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (i >= s_dd_n) return;
    s_dd_opts[i].on = !s_dd_opts[i].on;
    paint_pick_btn(lv_event_get_target(e), s_dd_opts[i].on);
}

static void on_picker_done(lv_event_t *e)
{
    (void)e;
    refresh_device_label();
    close_device_picker();
}

static void on_picker_cancel(lv_event_t *e)
{
    (void)e;
    for (size_t i = 0; i < s_dd_n; i++) s_dd_opts[i].on = s_dd_opts[i].saved_on;
    close_device_picker();
}

static void open_device_picker(lv_event_t *e)
{
    (void)e;
    if (s_pick_modal || s_dd_n == 0) return;
    s_pick_modal = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_pick_modal, 720, 520);
    lv_obj_center(s_pick_modal);
    lv_obj_set_style_bg_color(s_pick_modal, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_pick_modal, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_pick_modal, 20, 0);
    lv_obj_set_style_pad_all(s_pick_modal, 20, 0);
    lv_obj_set_flex_flow(s_pick_modal, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_pick_modal, 12, 0);
    lv_obj_remove_flag(s_pick_modal, LV_OBJ_FLAG_SCROLLABLE);

    for (size_t i = 0; i < s_dd_n; i++) s_dd_opts[i].saved_on = s_dd_opts[i].on;

    lv_obj_t *title = lv_label_create(s_pick_modal);
    lv_label_set_text(title, "Devices");
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);

    lv_obj_t *list = lv_obj_create(s_pick_modal);
    lv_obj_set_width(list, LV_PCT(100));
    lv_obj_set_flex_grow(list, 1);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 8, 0);

    for (size_t i = 0; i < s_dd_n; i++) {
        lv_obj_t *btn = lv_button_create(list);
        lv_obj_set_width(btn, LV_PCT(100));
        lv_obj_set_height(btn, 64);
        lv_obj_set_style_radius(btn, 12, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        paint_pick_btn(btn, s_dd_opts[i].on);
        lv_obj_add_event_cb(btn, on_device_toggle, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        lv_obj_t *lbl = lv_label_create(btn);
        lv_label_set_text(lbl, s_dd_opts[i].label);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(lbl, 640);
        lv_obj_set_style_text_font(lbl, &ui_font_name_32, 0);
        lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 8, 0);
    }

    lv_obj_t *btns = lv_obj_create(s_pick_modal);
    lv_obj_remove_style_all(btns);
    lv_obj_set_size(btns, LV_PCT(100), 56);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 12, 0);
    lv_obj_t *cancel = lv_button_create(btns);
    lv_obj_set_height(cancel, 56);
    lv_obj_set_flex_grow(cancel, 1);
    lv_obj_set_style_bg_color(cancel, UI_COLOR_SURFACE_HI, 0);
    lv_obj_set_style_shadow_width(cancel, 0, 0);
    lv_obj_add_event_cb(cancel, on_picker_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(cancel);
    lv_label_set_text(cl, "Cancel");
    lv_obj_set_style_text_font(cl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(cl, UI_COLOR_TEXT, 0);
    lv_obj_center(cl);
    lv_obj_t *done = lv_button_create(btns);
    lv_obj_set_height(done, 56);
    lv_obj_set_flex_grow(done, 1);
    lv_obj_set_style_bg_color(done, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_shadow_width(done, 0, 0);
    lv_obj_add_event_cb(done, on_picker_done, LV_EVENT_CLICKED, NULL);
    lv_obj_t *dl = lv_label_create(done);
    lv_label_set_text(dl, "Done");
    lv_obj_set_style_text_font(dl, &lv_font_montserrat_24, 0);
    lv_obj_center(dl);
}

static void load_device_options(void)
{
    free(s_dd_opts);
    s_dd_opts = NULL;
    s_dd_n = 0;

    rmaker_data_lock();
    size_t n = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&n);
    for (size_t i = 0; i < n; i++) {
        if (node_is_controller(&nodes[i]) || !nodes[i].id) continue;
        for (size_t d = 0; d < nodes[i].devices_count; d++) {
            const rmaker_device_t *dev = &nodes[i].devices[d];
            if (!dev->name) continue;
            const char *shown = (dev->display_name && dev->display_name[0]) ? dev->display_name : dev->name;
            sched_dd_opt_t *grown = realloc(s_dd_opts, (s_dd_n + 1) * sizeof(*s_dd_opts));
            if (!grown) continue;
            s_dd_opts = grown;
            memset(&s_dd_opts[s_dd_n], 0, sizeof(s_dd_opts[s_dd_n]));
            strncpy(s_dd_opts[s_dd_n].node_id, nodes[i].id, sizeof(s_dd_opts[s_dd_n].node_id) - 1);
            strncpy(s_dd_opts[s_dd_n].device, dev->name, sizeof(s_dd_opts[s_dd_n].device) - 1);
            strncpy(s_dd_opts[s_dd_n].label, shown, sizeof(s_dd_opts[s_dd_n].label) - 1);
            s_dd_n++;
        }
    }
    rmaker_data_unlock();
    if (!s_is_new && s_sched_id[0]) {
        for (size_t i = 0; i < s_dd_n; i++) {
            s_dd_opts[i].on = ui_schedules_has_device(s_sched_id, s_dd_opts[i].node_id, s_dd_opts[i].device);
        }
    }
    bool any = false;
    for (size_t i = 0; i < s_dd_n; i++) if (s_dd_opts[i].on) any = true;
    if (!any && s_node_id[0]) {
        for (size_t i = 0; i < s_dd_n; i++) {
            if (strcmp(s_dd_opts[i].node_id, s_node_id) == 0) {
                s_dd_opts[i].on = true;
                break;
            }
        }
    }
}

void ui_show_schedule_detail(const char *node_id, const char *schedule_id)
{
    s_is_new = !(node_id && schedule_id);
    memset(s_node_id, 0, sizeof(s_node_id));
    memset(s_sched_id, 0, sizeof(s_sched_id));
    if (node_id) {
        strncpy(s_node_id, node_id, sizeof(s_node_id) - 1);
    }
    if (schedule_id) {
        strncpy(s_sched_id, schedule_id, sizeof(s_sched_id) - 1);
    } else {
        snprintf(s_sched_id, sizeof(s_sched_id), "%08lx", (unsigned long)esp_random());
    }
    ui_schedule_form_t form;
    bool loaded = !s_is_new && ui_schedules_load_form(s_sched_id, s_node_id, &form);
    if (!loaded) {
        memset(&form, 0, sizeof(form));
        snprintf(form.name, sizeof(form.name), "Morning");
        form.enabled = true;
        form.power_on = true;
        form.day_mask = 0x7f;
        form.minutes = 8 * 60;
    }
    s_keep_enabled = form.enabled;
    s_once = loaded && form.day_mask == 0;
    for (int i = 0; i < 7; i++) {
        s_day_on[i] = (form.day_mask & (1 << i)) != 0;
    }

    load_device_options();

    bsp_display_lock(0);
    close_kb();
    close_device_picker();
    lv_obj_t *scr = lv_obj_create(NULL);
    ui_theme_apply_root(scr);
    ui_status_bar_create(scr, "");

    lv_obj_t *back = lv_button_create(scr);
    lv_obj_set_size(back, 64, 64);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 0, 68);
    lv_obj_set_style_radius(back, 32, 0);
    lv_obj_set_style_bg_color(back, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_border_width(back, 0, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_set_style_bg_color(back, UI_COLOR_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_add_event_cb(back, on_back, LV_EVENT_CLICKED, NULL);
    lv_obj_t *back_icon = lv_label_create(back);
    lv_label_set_text(back_icon, ICON_BACK);
    lv_obj_set_style_text_font(back_icon, UI_ICON_FONT_M, 0);
    lv_obj_set_style_text_color(back_icon, UI_COLOR_TEXT, 0);
    lv_obj_center(back_icon);

    lv_obj_t *heading = lv_label_create(scr);
    lv_label_set_text(heading, s_is_new ? "New schedule" : "Edit schedule");
    lv_obj_set_style_text_color(heading, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(heading, &lv_font_montserrat_32, 0);
    lv_obj_align_to(heading, back, LV_ALIGN_OUT_RIGHT_MID, 20, 0);

    lv_obj_t *body = lv_obj_create(scr);
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, LV_PCT(100), 500);
    lv_obj_align(body, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(body, 20, 0);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *col = lv_obj_create(body);
    lv_obj_set_height(col, LV_PCT(100));
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_bg_color(col, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(col, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(col, 28, 0);
    lv_obj_set_style_border_width(col, 0, 0);
    lv_obj_set_style_pad_all(col, 28, 0);
    lv_obj_set_style_pad_row(col, 14, 0);
    lv_obj_set_style_shadow_width(col, 0, 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *name_cap = lv_label_create(col);
    lv_label_set_text(name_cap, "Schedule Name");
    lv_obj_set_style_text_color(name_cap, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(name_cap, &lv_font_montserrat_20, 0);

    lv_obj_t *name_row = lv_obj_create(col);
    lv_obj_set_width(name_row, LV_PCT(100));
    lv_obj_set_height(name_row, 72);
    lv_obj_set_flex_flow(name_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(name_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_bg_color(name_row, lv_color_hex(0x121722), 0);
    lv_obj_set_style_bg_opa(name_row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(name_row, 16, 0);
    lv_obj_set_style_border_color(name_row, UI_COLOR_BORDER, 0);
    lv_obj_set_style_border_width(name_row, 1, 0);
    lv_obj_set_style_pad_hor(name_row, 16, 0);
    lv_obj_set_style_pad_column(name_row, 12, 0);
    lv_obj_set_style_shadow_width(name_row, 0, 0);
    lv_obj_remove_flag(name_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *name_icon = lv_obj_create(name_row);
    lv_obj_remove_style_all(name_icon);
    lv_obj_set_size(name_icon, 26, 26);
    lv_obj_set_style_radius(name_icon, 6, 0);
    lv_obj_set_style_border_width(name_icon, 2, 0);
    lv_obj_set_style_border_color(name_icon, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_bg_opa(name_icon, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(name_icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *name_icon_top = lv_obj_create(name_icon);
    lv_obj_remove_style_all(name_icon_top);
    lv_obj_set_size(name_icon_top, 26, 8);
    lv_obj_align(name_icon_top, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(name_icon_top, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_bg_opa(name_icon_top, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(name_icon_top, 4, 0);
    lv_obj_remove_flag(name_icon_top, LV_OBJ_FLAG_CLICKABLE);
    s_name = lv_textarea_create(name_row);
    lv_obj_set_height(s_name, 48);
    lv_obj_set_flex_grow(s_name, 1);
    lv_textarea_set_one_line(s_name, true);
    lv_textarea_set_placeholder_text(s_name, "Name");
    lv_textarea_set_text(s_name, form.name[0] ? form.name : "Morning");
    lv_obj_set_style_text_font(s_name, &ui_font_name_32, 0);
    /* Default theme is light, so typed text is near-black. The field sits
     * on 0x121722, so the glyphs disappear until the color is set. */
    lv_obj_set_style_text_color(s_name, UI_COLOR_TEXT, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_name, UI_COLOR_TEXT_DIM, LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_border_color(s_name, UI_COLOR_TEXT, LV_PART_CURSOR);
    {
        lv_obj_t *name_lbl = lv_textarea_get_label(s_name);
        if (name_lbl) {
            lv_obj_set_style_text_font(name_lbl, &ui_font_name_32, 0);
            lv_obj_set_style_text_color(name_lbl, UI_COLOR_TEXT, 0);
        }
    }
    lv_obj_set_style_bg_opa(s_name, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_name, 0, 0);
    lv_obj_set_style_pad_all(s_name, 0, 0);
    lv_obj_set_style_shadow_width(s_name, 0, 0);
    lv_obj_add_event_cb(s_name, open_kb, LV_EVENT_FOCUSED, NULL);
    lv_obj_add_event_cb(s_name, open_kb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *clear = lv_button_create(name_row);
    lv_obj_set_size(clear, 40, 40);
    lv_obj_set_style_radius(clear, 20, 0);
    lv_obj_set_style_bg_opa(clear, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(clear, 0, 0);
    lv_obj_set_style_border_width(clear, 0, 0);
    lv_obj_add_event_cb(clear, on_clear_name, LV_EVENT_CLICKED, NULL);
    lv_obj_t *clear_l = lv_label_create(clear);
    lv_label_set_text(clear_l, LV_SYMBOL_CLOSE);
    lv_obj_set_style_text_font(clear_l, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(clear_l, UI_COLOR_TEXT_DIM, 0);
    lv_obj_center(clear_l);

    lv_obj_t *rep_cap = lv_label_create(col);
    lv_label_set_text(rep_cap, "Repeat");
    lv_obj_set_style_text_color(rep_cap, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(rep_cap, &lv_font_montserrat_20, 0);
    lv_obj_set_style_margin_top(rep_cap, 8, 0);

    lv_obj_t *days = lv_obj_create(col);
    lv_obj_remove_style_all(days);
    lv_obj_set_size(days, LV_PCT(100), 64);
    lv_obj_set_flex_flow(days, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(days, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(days, 10, 0);
    /* Bit 0 is Monday, matching the schedule service. */
    static const char *dn[] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
    for (int i = 0; i < 7; i++) {
        lv_obj_t *b = lv_button_create(days);
        lv_obj_set_height(b, 56);
        lv_obj_set_flex_grow(b, 1);
        lv_obj_set_style_radius(b, 18, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        s_day_btns[i] = b;
        paint_day_btn(i);
        lv_obj_add_event_cb(b, on_day_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, dn[i]);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
        lv_obj_center(l);
    }

    lv_obj_t *dev_cap = lv_label_create(col);
    lv_label_set_text(dev_cap, "Devices");
    lv_obj_set_style_text_color(dev_cap, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(dev_cap, &lv_font_montserrat_20, 0);
    lv_obj_set_style_margin_top(dev_cap, 8, 0);

    lv_obj_t *dev_btn = lv_button_create(col);
    lv_obj_set_width(dev_btn, LV_PCT(100));
    lv_obj_set_height(dev_btn, 72);
    lv_obj_set_flex_flow(dev_btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dev_btn, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_bg_color(dev_btn, lv_color_hex(0x121722), 0);
    lv_obj_set_style_bg_opa(dev_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(dev_btn, 16, 0);
    lv_obj_set_style_border_color(dev_btn, UI_COLOR_BORDER, 0);
    lv_obj_set_style_border_width(dev_btn, 1, 0);
    lv_obj_set_style_shadow_width(dev_btn, 0, 0);
    lv_obj_set_style_pad_hor(dev_btn, 16, 0);
    lv_obj_set_style_pad_column(dev_btn, 12, 0);
    lv_obj_add_event_cb(dev_btn, open_device_picker, LV_EVENT_CLICKED, NULL);
    lv_obj_t *dev_icon = lv_label_create(dev_btn);
    lv_label_set_text(dev_icon, ICON_DEV_LIGHT);
    lv_obj_set_style_text_font(dev_icon, UI_ICON_FONT_M, 0);
    lv_obj_set_style_text_color(dev_icon, UI_COLOR_TEXT_DIM, 0);
    s_device_lbl = lv_label_create(dev_btn);
    lv_obj_set_flex_grow(s_device_lbl, 1);
    lv_label_set_long_mode(s_device_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(s_device_lbl, UI_COLOR_TEXT, 0);
    refresh_device_label();
    lv_obj_t *chev = lv_label_create(dev_btn);
    lv_label_set_text(chev, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_font(chev, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(chev, UI_COLOR_TEXT_DIM, 0);

    lv_obj_t *sw_row = lv_obj_create(col);
    lv_obj_remove_style_all(sw_row);
    lv_obj_set_width(sw_row, LV_PCT(100));
    lv_obj_set_height(sw_row, 56);
    lv_obj_set_style_margin_top(sw_row, 8, 0);
    lv_obj_set_flex_flow(sw_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(sw_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(sw_row, 16, 0);
    lv_obj_t *pw_l = lv_label_create(sw_row);
    lv_label_set_text(pw_l, "Turn on");
    lv_obj_set_style_text_color(pw_l, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(pw_l, &lv_font_montserrat_24, 0);
    s_power = lv_switch_create(sw_row);
    lv_obj_set_size(s_power, 72, 40);
    lv_obj_set_style_bg_color(s_power, lv_color_hex(0x2F6FE4), LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (form.power_on) lv_obj_add_state(s_power, LV_STATE_CHECKED);
    lv_obj_t *en_l = lv_label_create(sw_row);
    lv_label_set_text(en_l, "Enable");
    lv_obj_set_style_text_color(en_l, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(en_l, &lv_font_montserrat_24, 0);
    lv_obj_set_style_margin_left(en_l, 36, 0);
    s_enabled = lv_switch_create(sw_row);
    lv_obj_set_size(s_enabled, 72, 40);
    lv_obj_set_style_bg_color(s_enabled, lv_color_hex(0x2F6FE4), LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (form.enabled) lv_obj_add_state(s_enabled, LV_STATE_CHECKED);

    lv_obj_t *clock = lv_obj_create(body);
    lv_obj_set_size(clock, 440, LV_PCT(100));
    lv_obj_set_flex_flow(clock, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_bg_color(clock, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(clock, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(clock, 28, 0);
    lv_obj_set_style_border_width(clock, 0, 0);
    lv_obj_set_style_pad_all(clock, 24, 0);
    lv_obj_set_style_pad_row(clock, 12, 0);
    lv_obj_set_style_shadow_width(clock, 0, 0);
    lv_obj_remove_flag(clock, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *time_h = lv_obj_create(clock);
    lv_obj_remove_style_all(time_h);
    lv_obj_set_size(time_h, LV_PCT(100), 40);
    lv_obj_set_flex_flow(time_h, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(time_h, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(time_h, 10, 0);
    lv_obj_t *time_icon = lv_label_create(time_h);
    lv_label_set_text(time_icon, ICON_CLOCK);
    lv_obj_set_style_text_font(time_icon, UI_ICON_FONT_M, 0);
    lv_obj_set_style_text_color(time_icon, UI_COLOR_TEXT, 0);
    lv_obj_t *time_l = lv_label_create(time_h);
    lv_label_set_text(time_l, "Time");
    lv_obj_set_style_text_color(time_l, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(time_l, &lv_font_montserrat_24, 0);

    lv_obj_t *roll_wrap = lv_obj_create(clock);
    lv_obj_remove_style_all(roll_wrap);
    lv_obj_set_width(roll_wrap, LV_PCT(100));
    lv_obj_set_flex_grow(roll_wrap, 1);
    lv_obj_set_style_min_height(roll_wrap, 240, 0);
    lv_obj_remove_flag(roll_wrap, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *band = lv_obj_create(roll_wrap);
    lv_obj_set_size(band, LV_PCT(92), 64);
    lv_obj_align(band, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(band, lv_color_hex(0x2F6FE4), 0);
    lv_obj_set_style_bg_opa(band, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(band, 18, 0);
    lv_obj_set_style_border_width(band, 0, 0);
    lv_obj_remove_flag(band, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *div = lv_obj_create(roll_wrap);
    lv_obj_remove_style_all(div);
    lv_obj_set_size(div, 2, 160);
    lv_obj_align(div, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(div, lv_color_hex(0x3A4660), 0);
    lv_obj_set_style_bg_opa(div, LV_OPA_COVER, 0);

    static const char *hours =
        "00\n01\n02\n03\n04\n05\n06\n07\n08\n09\n10\n11\n"
        "12\n13\n14\n15\n16\n17\n18\n19\n20\n21\n22\n23";
    static const char *mins =
        "00\n01\n02\n03\n04\n05\n06\n07\n08\n09\n10\n11\n"
        "12\n13\n14\n15\n16\n17\n18\n19\n20\n21\n22\n23\n"
        "24\n25\n26\n27\n28\n29\n30\n31\n32\n33\n34\n35\n"
        "36\n37\n38\n39\n40\n41\n42\n43\n44\n45\n46\n47\n"
        "48\n49\n50\n51\n52\n53\n54\n55\n56\n57\n58\n59";
    s_hour = lv_roller_create(roll_wrap);
    lv_roller_set_options(s_hour, hours, LV_ROLLER_MODE_INFINITE);
    style_time_roller(s_hour);
    lv_obj_align(s_hour, LV_ALIGN_LEFT_MID, 8, 0);
    lv_roller_set_selected(s_hour, form.minutes / 60, LV_ANIM_OFF);
    s_min = lv_roller_create(roll_wrap);
    lv_roller_set_options(s_min, mins, LV_ROLLER_MODE_INFINITE);
    style_time_roller(s_min);
    lv_obj_align(s_min, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_roller_set_selected(s_min, form.minutes % 60, LV_ANIM_OFF);
    lv_obj_move_foreground(div);

    lv_obj_t *save = lv_button_create(clock);
    lv_obj_set_width(save, LV_PCT(100));
    lv_obj_set_height(save, 72);
    lv_obj_set_style_radius(save, 18, 0);
    lv_obj_set_style_bg_color(save, lv_color_hex(0x2F6FE4), 0);
    lv_obj_set_style_shadow_width(save, 0, 0);
    lv_obj_add_event_cb(save, on_save, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = lv_label_create(save);
    lv_label_set_text(sl, "Save");
    lv_obj_set_style_text_font(sl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(sl, UI_COLOR_TEXT, 0);
    lv_obj_center(sl);
    if (!s_is_new) {
        lv_obj_t *del = lv_button_create(clock);
        lv_obj_set_width(del, LV_PCT(100));
        lv_obj_set_height(del, 56);
        lv_obj_set_style_radius(del, 16, 0);
        lv_obj_set_style_bg_opa(del, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_color(del, lv_color_hex(0x8A3A3A), 0);
        lv_obj_set_style_border_width(del, 1, 0);
        lv_obj_set_style_shadow_width(del, 0, 0);
        lv_obj_add_event_cb(del, on_delete, LV_EVENT_CLICKED, NULL);
        lv_obj_t *dl = lv_label_create(del);
        lv_label_set_text(dl, "Delete");
        lv_obj_set_style_text_font(dl, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(dl, lv_color_hex(0xE07A7A), 0);
        lv_obj_center(dl);
    }

    ui_nav_load(scr);
    bsp_display_unlock();
    ESP_LOGI(TAG, "schedule detail new=%d node=%s id=%s", s_is_new, s_node_id, s_sched_id);
}
