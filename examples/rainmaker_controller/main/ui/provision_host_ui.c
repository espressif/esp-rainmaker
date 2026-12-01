/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sdkconfig.h"

#if CONFIG_EXAMPLE_RM_PROVISION_ENABLE

#include "provision_host_ui.h"
#include "provision_host.h"
#include "prov_panel.h"
#include "app_provision.h"
#include "app_user_api_ready.h"
#include "rmaker_data.h"
#include "theme.h"
#include "ui.h"
#include "ui_nav.h"
#include "icons.h"
#include "status_bar.h"
#include "screen_idle.h"
#include "ui_prefetch.h"
#include "bsp/m5stack_tab5.h"
#include "esp_log.h"

#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

static const char *TAG = "prov_host_ui";

#define ANSWER_MAX 128

typedef struct {
    int kind; /* 0=int, 1=line, 2=secret */
    int i;
    char s[ANSWER_MAX];
    esp_err_t err;
} host_answer_t;

typedef struct {
    uint32_t gen;
    esp_err_t err;
    size_t count;
    app_provision_peer_t peers[APP_PROVISION_SCAN_MAX];
} scan_msg_t;

typedef struct {
    uint32_t gen;
    size_t count;
    app_provision_peer_t peers[APP_PROVISION_SCAN_MAX];
} prov_job_t;

typedef struct {
    uint32_t gen;
    int ok;
    int fail;
    int tz_warn;
    bool cancelled;
} prov_done_t;

static QueueHandle_t s_ans_q;
static lv_obj_t *s_dim;
static lv_obj_t *s_modal;
static lv_obj_t *s_kb;
static lv_obj_t *s_status;
static lv_obj_t *s_input;
static char s_prompt[160];
static bool s_secret;
static bool s_allow_empty;

static lv_obj_t *s_screen;
static lv_obj_t *s_list;
static lv_obj_t *s_page_status;
static lv_obj_t *s_rescan_btn;
static lv_obj_t *s_all_btn;
static lv_obj_t *s_all_lbl;
static lv_obj_t *s_prov_btn;
static lv_obj_t *s_prov_lbl;
static lv_obj_t *s_action_bar;
static lv_obj_t *s_steps;
static lv_obj_t *s_step_dot[3];
static lv_obj_t *s_step_lbl[3];
static lv_obj_t *s_success;
static lv_obj_t *s_warn_lbl;
static lv_obj_t *s_fail_lbl;
static lv_obj_t *s_done_row;
static lv_obj_t *s_done_btn;
static lv_obj_t *s_home_btn;
static int s_step_state[3];

static const char *const s_step_text[3] = {
    "Confirming Node Association",
    "Confirming Wi-Fi connection",
    "Setting up the Node",
};

static app_provision_peer_t s_peers[APP_PROVISION_SCAN_MAX];
static bool s_selected[APP_PROVISION_SCAN_MAX];
static size_t s_peer_count;
static uint32_t s_gen;
static atomic_bool s_cancel;
static bool s_scanning;
static bool s_provisioning;
static bool s_worker_busy;
static char s_result[160];

static void start_scan(void);
static void refresh_buttons(void);
static void on_row_clicked(lv_event_t *e);

static void close_modal(void)
{
    if (s_modal && lv_obj_is_valid(s_modal)) {
        lv_obj_delete_async(s_modal);
    }
    if (s_kb && lv_obj_is_valid(s_kb)) {
        lv_obj_delete_async(s_kb);
    }
    if (s_dim && lv_obj_is_valid(s_dim)) {
        lv_obj_delete_async(s_dim);
    }
    s_modal = NULL;
    s_kb = NULL;
    s_dim = NULL;
    s_status = NULL;
    s_input = NULL;
}

static void post_answer(const host_answer_t *ans)
{
    if (s_ans_q) {
        xQueueOverwrite(s_ans_q, ans);
    }
    bsp_display_lock(0);
    close_modal();
    bsp_display_unlock();
}

static void on_ok(lv_event_t *e)
{
    (void)e;
    host_answer_t ans = {0};
    ans.kind = s_secret ? 2 : 1;
    if (s_input) {
        const char *txt = lv_textarea_get_text(s_input);
        if (txt) {
            snprintf(ans.s, sizeof(ans.s), "%s", txt);
        }
    }
    ans.err = ESP_OK;
    post_answer(&ans);
}

static void on_skip(lv_event_t *e)
{
    (void)e;
    host_answer_t ans = { .err = ESP_OK, .kind = 1 };
    post_answer(&ans);
}

static void on_cancel(lv_event_t *e)
{
    (void)e;
    s_cancel = true;
    host_answer_t ans = { .err = ESP_FAIL };
    post_answer(&ans);
}

static void show_prompt_modal(const char *prompt, bool secret, bool allow_empty)
{
    if (prompt != s_prompt) {
        snprintf(s_prompt, sizeof(s_prompt), "%s", prompt ? prompt : "");
    }
    s_secret = secret;
    s_allow_empty = allow_empty;

    close_modal();

    s_dim = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_dim);
    lv_obj_set_size(s_dim, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_dim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_dim, LV_OPA_50, 0);

    s_modal = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_modal, 880, 250);
    lv_obj_align(s_modal, LV_ALIGN_TOP_MID, 0, 24);
    lv_obj_set_style_bg_color(s_modal, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_modal, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_modal, 20, 0);
    lv_obj_set_style_pad_all(s_modal, 24, 0);
    lv_obj_set_flex_flow(s_modal, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_modal, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(s_modal, 12, 0);
    lv_obj_remove_flag(s_modal, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(s_modal);
    lv_label_set_text(title, s_prompt);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(title, LV_PCT(100));
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);

    s_status = lv_label_create(s_modal);
    lv_label_set_text(s_status, "");
    lv_obj_set_style_text_color(s_status, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(s_status, &lv_font_montserrat_20, 0);

    s_input = lv_textarea_create(s_modal);
    lv_obj_set_width(s_input, LV_PCT(100));
    lv_textarea_set_one_line(s_input, true);
    lv_textarea_set_password_mode(s_input, secret);
    lv_textarea_set_max_length(s_input, 64);
    lv_obj_set_style_text_font(s_input, &lv_font_montserrat_24, 0);
    lv_obj_add_event_cb(s_input, on_ok, LV_EVENT_READY, NULL);

    lv_obj_t *row = lv_obj_create(s_modal);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 56);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);

    if (allow_empty) {
        lv_obj_t *skip = lv_button_create(row);
        lv_obj_set_size(skip, 140, 56);
        lv_obj_add_event_cb(skip, on_skip, LV_EVENT_CLICKED, NULL);
        lv_obj_t *sl = lv_label_create(skip);
        lv_label_set_text(sl, "Skip");
        lv_obj_center(sl);
    }

    lv_obj_t *cancel = lv_button_create(row);
    lv_obj_set_size(cancel, 140, 56);
    lv_obj_add_event_cb(cancel, on_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(cancel);
    lv_label_set_text(cl, "Cancel");
    lv_obj_center(cl);

    lv_obj_t *ok = lv_button_create(row);
    lv_obj_set_size(ok, 140, 56);
    lv_obj_set_style_bg_color(ok, UI_COLOR_ACCENT, 0);
    lv_obj_add_event_cb(ok, on_ok, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ol = lv_label_create(ok);
    lv_label_set_text(ol, "OK");
    lv_obj_center(ol);

    s_kb = lv_keyboard_create(lv_layer_top());
    lv_obj_set_size(s_kb, LV_PCT(100), 380);
    lv_obj_set_style_text_font(s_kb, &lv_font_montserrat_24, LV_PART_ITEMS);
    lv_obj_align(s_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(s_kb, s_input);
    lv_obj_add_event_cb(s_kb, on_cancel, LV_EVENT_CANCEL, NULL);
}

static void show_prompt_async(void *unused)
{
    (void)unused;
    if (!atomic_load(&s_cancel)) {
        show_prompt_modal(s_prompt, s_secret, s_allow_empty);
    }
}

static esp_err_t wait_for_answer(const char *prompt, bool secret, bool allow_empty, host_answer_t *ans)
{
    bsp_display_lock(0);
    if (atomic_load(&s_cancel) || !s_ans_q) {
        bsp_display_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    xQueueReset(s_ans_q);
    snprintf(s_prompt, sizeof(s_prompt), "%s", prompt ? prompt : "");
    s_secret = secret;
    s_allow_empty = allow_empty;
    lv_result_t queued = lv_async_call(show_prompt_async, NULL);
    bsp_display_unlock();
    if (queued != LV_RESULT_OK) {
        return ESP_ERR_NO_MEM;
    }
    if (xQueueReceive(s_ans_q, ans, pdMS_TO_TICKS(120000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return ans->err;
}

static int ui_read_int(const char *prompt, void *ctx)
{
    (void)ctx;
    host_answer_t ans = {0};
    if (wait_for_answer(prompt ? prompt : "Select", false, false, &ans) != ESP_OK) {
        return -1;
    }
    return atoi(ans.s);
}

static esp_err_t ui_read_line(const char *prompt, char *buf, size_t buf_len,
                              const char *default_val, bool allow_empty, bool echo, void *ctx)
{
    (void)echo;
    (void)ctx;
    host_answer_t ans = {0};
    esp_err_t err = wait_for_answer(prompt, false, allow_empty, &ans);
    if (err != ESP_OK) {
        return err;
    }
    if (ans.s[0] == '\0') {
        if (default_val) {
            snprintf(buf, buf_len, "%s", default_val);
            return ESP_OK;
        }
        if (allow_empty) {
            buf[0] = '\0';
            return ESP_OK;
        }
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(buf, buf_len, "%s", ans.s);
    return ESP_OK;
}

static esp_err_t ui_read_secret(const char *prompt, char *buf, size_t buf_len,
                                const char *default_val, bool allow_empty, void *ctx)
{
    (void)ctx;
    host_answer_t ans = {0};
    esp_err_t err = wait_for_answer(prompt, true, allow_empty, &ans);
    if (err != ESP_OK) {
        return err;
    }
    if (ans.s[0] == '\0' && default_val) {
        snprintf(buf, buf_len, "%s", default_val);
        return ESP_OK;
    }
    if (ans.s[0] == '\0' && !allow_empty) {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(buf, buf_len, "%s", ans.s);
    return ESP_OK;
}

static void paint_step(int index)
{
    if (index < 0 || index > 2) {
        return;
    }
    lv_obj_t *dot = s_step_dot[index];
    lv_obj_t *lbl = s_step_lbl[index];
    if (!dot || !lv_obj_is_valid(dot) || !lbl || !lv_obj_is_valid(lbl)) {
        return;
    }
    lv_obj_t *mark = lv_obj_get_child(dot, 0);
    int state = s_step_state[index];
    lv_color_t accent = UI_COLOR_ACCENT;
    lv_color_t fail = lv_color_hex(0xFF8A80);
    if (state == 2) {
        lv_obj_set_style_bg_color(dot, accent, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(dot, 0, 0);
        if (mark) {
            lv_label_set_text(mark, LV_SYMBOL_OK);
            lv_obj_set_style_text_color(mark, lv_color_hex(0x0B0E14), 0);
        }
        lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
    } else if (state == 3) {
        lv_obj_set_style_bg_color(dot, fail, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(dot, 0, 0);
        if (mark) {
            lv_label_set_text(mark, "!");
            lv_obj_set_style_text_color(mark, lv_color_hex(0x0B0E14), 0);
        }
        lv_obj_set_style_text_color(lbl, fail, 0);
    } else if (state == 1) {
        lv_obj_set_style_bg_opa(dot, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_color(dot, accent, 0);
        lv_obj_set_style_border_width(dot, 3, 0);
        if (mark) {
            lv_label_set_text(mark, "");
        }
        lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
    } else {
        lv_obj_set_style_bg_opa(dot, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_color(dot, UI_COLOR_TEXT_FAINT, 0);
        lv_obj_set_style_border_width(dot, 2, 0);
        if (mark) {
            lv_label_set_text(mark, "");
        }
        lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT_DIM, 0);
    }
}

static void show_steps_panel(void)
{
    if (s_list && lv_obj_is_valid(s_list)) {
        lv_obj_add_flag(s_list, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_action_bar && lv_obj_is_valid(s_action_bar)) {
        lv_obj_add_flag(s_action_bar, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_steps && lv_obj_is_valid(s_steps)) {
        lv_obj_remove_flag(s_steps, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_steps);
    }
}

static void hide_steps_panel(void)
{
    if (s_steps && lv_obj_is_valid(s_steps)) {
        lv_obj_add_flag(s_steps, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_list && lv_obj_is_valid(s_list)) {
        lv_obj_remove_flag(s_list, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_action_bar && lv_obj_is_valid(s_action_bar)) {
        lv_obj_remove_flag(s_action_bar, LV_OBJ_FLAG_HIDDEN);
    }
}

static void reset_steps(void)
{
    for (int i = 0; i < 3; i++) {
        s_step_state[i] = 0;
        paint_step(i);
    }
    if (s_success && lv_obj_is_valid(s_success)) {
        lv_label_set_text(s_success, "");
        lv_obj_add_flag(s_success, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_warn_lbl && lv_obj_is_valid(s_warn_lbl)) {
        lv_label_set_text(s_warn_lbl, "");
        lv_obj_add_flag(s_warn_lbl, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_fail_lbl && lv_obj_is_valid(s_fail_lbl)) {
        lv_label_set_text(s_fail_lbl, "");
        lv_obj_add_flag(s_fail_lbl, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_done_row && lv_obj_is_valid(s_done_row)) {
        lv_obj_add_flag(s_done_row, LV_OBJ_FLAG_HIDDEN);
    }
    show_steps_panel();
}

static bool handle_provstep(const char *msg)
{
    if (strncmp(msg, "provstep:", 9) != 0) {
        return false;
    }
    const char *rest = msg + 9;
    if (strcmp(rest, "reset") == 0) {
        reset_steps();
        return true;
    }
    if (rest[0] < '1' || rest[0] > '3' || rest[1] != ':') {
        return true;
    }
    int index = rest[0] - '1';
    const char *st = rest + 2;
    if (strcmp(st, "run") == 0) {
        s_step_state[index] = 1;
    } else if (strcmp(st, "ok") == 0) {
        s_step_state[index] = 2;
    } else if (strcmp(st, "fail") == 0 || strcmp(st, "warn") == 0) {
        s_step_state[index] = 3;
    }
    show_steps_panel();
    paint_step(index);
    return true;
}

/* lv_async_call inserts a timer at the head, so a burst of notifies runs
 * newest-first. A late "provstep:3:ok" from the previous device then
 * redraws the check after "provstep:reset". Drain a FIFO queue instead. */
static QueueHandle_t s_notify_q;
static bool s_notify_drain;

static void handle_notify_msg(char *msg)
{
    if (msg && handle_provstep(msg)) {
        free(msg);
        return;
    }
    if (s_status && lv_obj_is_valid(s_status) && msg) {
        lv_label_set_text(s_status, msg);
    }
    if (s_page_status && lv_obj_is_valid(s_page_status) && msg) {
        lv_label_set_text(s_page_status, msg);
    }
    free(msg);
}

static void notify_drain(void *unused)
{
    (void)unused;
    for (;;) {
        char *msg = NULL;
        if (!s_notify_q || xQueueReceive(s_notify_q, &msg, 0) != pdTRUE) {
            s_notify_drain = false;
            if (!s_notify_q || uxQueueMessagesWaiting(s_notify_q) == 0) {
                return;
            }
            s_notify_drain = true;
            continue;
        }
        handle_notify_msg(msg);
    }
}

static void ui_notify(const char *msg, void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "%s", msg ? msg : "");
    if (!msg) {
        return;
    }
    if (!s_notify_q) {
        s_notify_q = xQueueCreate(48, sizeof(char *));
    }
    char *copy = strdup(msg);
    if (!copy || !s_notify_q || xQueueSend(s_notify_q, &copy, 0) != pdTRUE) {
        free(copy);
        return;
    }
    bsp_display_lock(0);
    if (!s_notify_drain) {
        s_notify_drain = true;
        if (lv_async_call(notify_drain, NULL) != LV_RESULT_OK) {
            notify_drain(NULL);
        }
    }
    bsp_display_unlock();
}

static const app_provision_host_t s_host = {
    .read_int = ui_read_int,
    .read_line = ui_read_line,
    .read_secret = ui_read_secret,
    .notify = ui_notify,
    .ctx = NULL,
};

static void set_page_status(const char *text)
{
    if (s_page_status && lv_obj_is_valid(s_page_status)) {
        lv_label_set_text(s_page_status, text ? text : "");
    }
}

static bool controller_ssid(char *buf, size_t len)
{
    ui_net_status_t st;
    if (!buf || len == 0) {
        return false;
    }
    buf[0] = '\0';
    /* Filled from WIFI_EVENT_STA_CONNECTED. Do not call
     * esp_wifi_sta_get_ap_info() here: that is an RPC to the C6 and this
     * helper runs on the LVGL task. */
    ui_prov_panel_get_status(&st);
    if (st.ssid[0] == '\0') {
        return false;
    }
    snprintf(buf, len, "%s", st.ssid);
    return true;
}

/* device_type comes from the BLE manufacturer payload (big-endian at
 * offset 8). 1–15 follow the Tospo product ids; 0x0005/0x0080/0x0101/0xFFF1
 * are the RainMaker standard types. 0x0005 collides with Tospo fan-light
 * and is shown as a light. 13 is a sensor. */
static void peer_style(const app_provision_peer_t *peer, const char **icon,
                       const char **label, uint32_t *color, char *fallback, size_t fallback_len)
{
    *icon = ICON_GRID;
    *label = "Device";
    *color = 0x6FA8FF;
    if (!peer->has_device_type) {
        *label = "Unknown";
        return;
    }
    switch (peer->device_type) {
    case 1:
    case 2:
    case 3:
    case 4:
        *icon = ICON_DEV_LIGHT_DOWN;
        *label = "Downlight";
        *color = 0xFFD54F;
        break;
    case 5:
        *icon = ICON_DEV_LIGHT;
        *label = "Light";
        *color = 0xFFD54F;
        break;
    case 6:
    case 7:
    case 8:
    case 10:
        *icon = ICON_DEV_LIGHT_CEILING;
        *label = "Ceiling light";
        *color = 0xFFD54F;
        break;
    case 9:
        *icon = ICON_DINE_LAMP;
        *label = "Pendant";
        *color = 0xFFD54F;
        break;
    case 11:
    case 12:
        *icon = ICON_DEV_LIGHT;
        *label = "Wall light";
        *color = 0xFFE082;
        break;
    case 13:
        /* Drawn in the row, not a font glyph. The thermostat codepoint
         * does not read as a sensor at this size. */
        *icon = NULL;
        *label = "Sensor";
        *color = 0x4FC3F7;
        break;
    case 14:
        *icon = ICON_DEV_LIGHT;
        *label = "Flood light";
        *color = 0xFFE082;
        break;
    case 15:
        *icon = ICON_DEV_LIGHT_STRIP;
        *label = "Light strip";
        *color = 0xFFD54F;
        break;
    case 0x0080:
        *icon = ICON_DEV_OUTLET;
        *label = "Switch";
        *color = 0x4FC3F7;
        break;
    case 0x0101:
        *icon = ICON_DEV_LOCK;
        *label = "User auth";
        *color = 0xCE93D8;
        break;
    case 0xFFF1:
        *icon = ICON_GRID;
        *label = "Controller";
        *color = 0x6FA8FF;
        break;
    default:
        if (fallback && fallback_len > 0) {
            snprintf(fallback, fallback_len, "Type 0x%04X", peer->device_type);
            *label = fallback;
        }
        break;
    }
}

/* Vertical stem plus a round bulb. Stays readable without a font glyph. */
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

/* Two short bars, rotated into a tick. The icon font has no check glyph. */
static void add_green_check(lv_obj_t *circle)
{
    lv_color_t g = lv_color_hex(0x34C759);

    lv_obj_t *left = lv_obj_create(circle);
    lv_obj_remove_style_all(left);
    lv_obj_set_size(left, 8, 3);
    lv_obj_set_style_bg_color(left, g, 0);
    lv_obj_set_style_bg_opa(left, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(left, 2, 0);
    lv_obj_set_style_transform_pivot_x(left, 7, 0);
    lv_obj_set_style_transform_pivot_y(left, 1, 0);
    lv_obj_set_style_transform_rotation(left, 500, 0);
    lv_obj_align(left, LV_ALIGN_CENTER, -4, 2);
    lv_obj_remove_flag(left, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *right = lv_obj_create(circle);
    lv_obj_remove_style_all(right);
    lv_obj_set_size(right, 14, 3);
    lv_obj_set_style_bg_color(right, g, 0);
    lv_obj_set_style_bg_opa(right, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(right, 2, 0);
    lv_obj_set_style_transform_pivot_x(right, 1, 0);
    lv_obj_set_style_transform_pivot_y(right, 1, 0);
    lv_obj_set_style_transform_rotation(right, -520, 0);
    lv_obj_align(right, LV_ALIGN_CENTER, 4, -1);
    lv_obj_remove_flag(right, LV_OBJ_FLAG_CLICKABLE);
}

static void rebuild_list(void)
{
    if (!s_list || !lv_obj_is_valid(s_list)) {
        return;
    }
    lv_obj_clean(s_list);
    if (s_peer_count == 0) {
        lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_t *empty = lv_label_create(s_list);
        lv_label_set_text(empty, s_scanning
                          ? "Scanning..."
                          : "No devices in provisioning mode.");
        lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(empty, LV_PCT(80));
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(empty, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(empty, &lv_font_montserrat_24, 0);
        return;
    }
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    for (size_t i = 0; i < s_peer_count; i++) {
        const app_provision_peer_t *peer = &s_peers[i];
        char fallback[24];
        const char *icon = ICON_GRID;
        const char *kind = "Device";
        uint32_t color = 0x6FA8FF;
        peer_style(peer, &icon, &kind, &color, fallback, sizeof(fallback));

        lv_obj_t *row = lv_obj_create(s_list);
        lv_obj_set_size(row, LV_PCT(100), 96);
        lv_obj_set_style_bg_color(row, UI_COLOR_SURFACE_HI, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_border_width(row, 2, 0);
        lv_obj_set_style_border_color(row, s_selected[i] ? UI_COLOR_ACCENT : UI_COLOR_BORDER, 0);
        lv_obj_set_style_pad_all(row, 12, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 16, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, on_row_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *mark = lv_obj_create(row);
        lv_obj_remove_style_all(mark);
        lv_obj_set_size(mark, 28, 28);
        lv_obj_set_style_radius(mark, 14, 0);
        lv_obj_set_style_border_width(mark, 2, 0);
        lv_obj_set_style_bg_opa(mark, LV_OPA_TRANSP, 0);
        if (s_selected[i]) {
            lv_obj_set_style_border_color(mark, lv_color_hex(0x34C759), 0);
            add_green_check(mark);
        } else {
            lv_obj_set_style_border_color(mark, UI_COLOR_TEXT_DIM, 0);
        }
        lv_obj_remove_flag(mark, LV_OBJ_FLAG_CLICKABLE);

        if (!icon) {
            make_sensor_mark(row, color);
        } else {
            lv_obj_t *glyph = lv_label_create(row);
            lv_label_set_text(glyph, icon);
            lv_obj_set_style_text_font(glyph, UI_ICON_FONT_M, 0);
            lv_obj_set_style_text_color(glyph, lv_color_hex(color), 0);
            lv_obj_remove_flag(glyph, LV_OBJ_FLAG_CLICKABLE);
        }

        lv_obj_t *col = lv_obj_create(row);
        lv_obj_remove_style_all(col);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_height(col, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(col, 4, 0);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *name = lv_label_create(col);
        lv_label_set_text(name, peer->name[0] ? peer->name : "(no name)");
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_set_width(name, LV_PCT(100));
        lv_obj_set_style_text_color(name, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(name, &lv_font_montserrat_24, 0);
        lv_obj_remove_flag(name, LV_OBJ_FLAG_CLICKABLE);

        char sub[80];
        snprintf(sub, sizeof(sub), "%s  |  %s", kind, peer->addr);
        lv_obj_t *detail = lv_label_create(col);
        lv_label_set_text(detail, sub);
        lv_label_set_long_mode(detail, LV_LABEL_LONG_DOT);
        lv_obj_set_width(detail, LV_PCT(100));
        lv_obj_set_style_text_color(detail, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(detail, &lv_font_montserrat_20, 0);
        lv_obj_remove_flag(detail, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void apply_list_async(void *unused)
{
    (void)unused;
    if (!s_screen || !lv_obj_is_valid(s_screen)) {
        return;
    }
    rebuild_list();
    refresh_buttons();
}

static void on_row_clicked(lv_event_t *e)
{
    if (s_scanning || s_provisioning) {
        return;
    }
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || (size_t)idx >= s_peer_count) {
        return;
    }
    s_selected[idx] = !s_selected[idx];
    lv_async_call(apply_list_async, NULL);
}

static size_t selected_count(void)
{
    size_t n = 0;
    for (size_t i = 0; i < s_peer_count; i++) {
        if (s_selected[i]) {
            n++;
        }
    }
    return n;
}

static void refresh_buttons(void)
{
    bool busy = s_scanning || s_provisioning;
    if (s_rescan_btn && lv_obj_is_valid(s_rescan_btn)) {
        if (busy) {
            lv_obj_add_state(s_rescan_btn, LV_STATE_DISABLED);
        } else {
            lv_obj_remove_state(s_rescan_btn, LV_STATE_DISABLED);
        }
    }
    size_t n = selected_count();
    char ssid[33];
    bool have_wifi = controller_ssid(ssid, sizeof(ssid));
    if (s_prov_btn && lv_obj_is_valid(s_prov_btn)) {
        if (busy || n == 0 || !have_wifi) {
            lv_obj_add_state(s_prov_btn, LV_STATE_DISABLED);
        } else {
            lv_obj_remove_state(s_prov_btn, LV_STATE_DISABLED);
        }
    }
    if (s_prov_lbl && lv_obj_is_valid(s_prov_lbl)) {
        char text[32];
        if (n > 0) {
            snprintf(text, sizeof(text), "Provision (%u)", (unsigned)n);
        } else {
            snprintf(text, sizeof(text), "Provision");
        }
        lv_label_set_text(s_prov_lbl, text);
    }
    bool all = s_peer_count > 0 && n == s_peer_count;
    if (s_all_lbl && lv_obj_is_valid(s_all_lbl)) {
        lv_label_set_text(s_all_lbl, all ? "Clear" : "Select all");
    }
    if (s_all_btn && lv_obj_is_valid(s_all_btn)) {
        if (s_peer_count < 2 || busy) {
            lv_obj_add_flag(s_all_btn, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(s_all_btn, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void on_scan_done(void *p)
{
    scan_msg_t *msg = p;
    if (!msg) {
        s_scanning = false;
        s_worker_busy = false;
        set_page_status("Scan failed. Tap Rescan.");
        refresh_buttons();
        return;
    }
    s_scanning = false;
    s_worker_busy = false;
    if (msg->gen != s_gen || !s_screen || !lv_obj_is_valid(s_screen)) {
        free(msg);
        if (s_screen && lv_obj_is_valid(s_screen) && !s_provisioning) {
            start_scan();
        }
        return;
    }
    s_peer_count = (msg->err == ESP_OK) ? msg->count : 0;
    if (s_peer_count > APP_PROVISION_SCAN_MAX) {
        s_peer_count = APP_PROVISION_SCAN_MAX;
    }
    if (msg->err == ESP_OK && s_peer_count > 0) {
        memcpy(s_peers, msg->peers, sizeof(s_peers[0]) * s_peer_count);
    }
    memset(s_selected, 0, sizeof(s_selected));
    if (s_peer_count == 1) {
        s_selected[0] = true;
    }
    rebuild_list();

    if (s_result[0]) {
        set_page_status(s_result);
        s_result[0] = '\0';
    } else if (msg->err != ESP_OK) {
        set_page_status("Scan failed. Tap Rescan.");
    } else if (s_peer_count == 0) {
        set_page_status("No devices in provisioning mode. Tap Rescan.");
    } else {
        char ssid[33];
        char buf[128];
        if (controller_ssid(ssid, sizeof(ssid))) {
            snprintf(buf, sizeof(buf), "%u device(s). Wi-Fi: %s",
                     (unsigned)s_peer_count, ssid);
        } else {
            snprintf(buf, sizeof(buf),
                     "%u device(s). Connect this controller to Wi-Fi first.",
                     (unsigned)s_peer_count);
        }
        set_page_status(buf);
    }
    refresh_buttons();
    free(msg);
}

typedef struct {
    uint8_t kind; /* 1 = scan, 2 = provision */
    uint32_t gen;
    prov_job_t *job;
} prov_work_t;

static QueueHandle_t s_prov_q;
static bool ensure_prov_worker(void);

static void scan_once(uint32_t gen)
{
    scan_msg_t *msg = calloc(1, sizeof(*msg));
    if (msg) {
        msg->gen = gen;
        msg->err = app_provision_scan(CONFIG_EXAMPLE_RM_PROVISION_NAME_PREFIX,
                                      CONFIG_EXAMPLE_RM_PROVISION_SCAN_TIMEOUT_MS,
                                      msg->peers, APP_PROVISION_SCAN_MAX, &msg->count);
    }
    bsp_display_lock(0);
    if (lv_async_call(on_scan_done, msg) != LV_RESULT_OK) {
        on_scan_done(msg);
    }
    bsp_display_unlock();
}

static void start_scan(void)
{
    if (!s_screen || !lv_obj_is_valid(s_screen)) {
        return;
    }
    if (s_worker_busy || s_provisioning) {
        return;
    }
    s_gen++;
    s_scanning = true;
    s_worker_busy = true;
    s_peer_count = 0;
    memset(s_selected, 0, sizeof(s_selected));
    set_page_status("Scanning for devices...");
    rebuild_list();
    refresh_buttons();
    prov_work_t msg = { .kind = 1, .gen = s_gen };
    if (!ensure_prov_worker() || xQueueSend(s_prov_q, &msg, 0) != pdTRUE) {
        ESP_LOGE(TAG, "scan not queued, internal free %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        s_scanning = false;
        s_worker_busy = false;
        set_page_status("Couldn't start scan.");
        refresh_buttons();
    }
}

static void show_count_line(lv_obj_t *lbl, const char *text, lv_color_t color)
{
    if (!lbl || !lv_obj_is_valid(lbl)) {
        return;
    }
    if (!text || !text[0]) {
        lv_label_set_text(lbl, "");
        lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_color(lbl, color, 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_HIDDEN);
}

static void on_prov_done(void *p)
{
    prov_done_t *done = p;
    s_provisioning = false;
    s_worker_busy = false;
    /* Success, failure, and cancel all restart the sleep countdown here. */
    screen_idle_release();
    if (!done) {
        if (s_screen && lv_obj_is_valid(s_screen)) {
            set_page_status("Couldn't start provisioning.");
            refresh_buttons();
        }
        return;
    }
    bool current = done->gen == s_gen && s_screen && lv_obj_is_valid(s_screen);
    if (current) {
        char ok_line[64] = {0};
        char fail_line[64] = {0};
        if (done->ok > 0) {
            snprintf(ok_line, sizeof(ok_line), "%d %s Added Successfully!",
                     done->ok, done->ok == 1 ? "Device" : "Devices");
        }
        if (done->fail > 0) {
            snprintf(fail_line, sizeof(fail_line), "%d %s Failed",
                     done->fail, done->fail == 1 ? "Device" : "Devices");
        }
        if (done->cancelled && !ok_line[0] && !fail_line[0]) {
            snprintf(ok_line, sizeof(ok_line), "Provisioning stopped");
        }
        char tz_line[48] = {0};
        if (done->tz_warn > 0) {
            snprintf(tz_line, sizeof(tz_line), "Timezone setup failed");
        }
        if (ok_line[0] && fail_line[0]) {
            snprintf(s_result, sizeof(s_result), "%s %s", ok_line, fail_line);
        } else if (fail_line[0]) {
            snprintf(s_result, sizeof(s_result), "%s", fail_line);
        } else {
            snprintf(s_result, sizeof(s_result), "%s", ok_line);
        }
        if (tz_line[0]) {
            size_t used = strnlen(s_result, sizeof(s_result) - 1);
            if (used > 0 && used + 1 < sizeof(s_result)) {
                s_result[used++] = ' ';
                s_result[used] = '\0';
            }
            size_t room = sizeof(s_result) - used;
            if (room > 1) {
                strncat(s_result, tz_line, room - 1);
            }
        }
        set_page_status(s_result);
        show_count_line(s_success, ok_line, UI_COLOR_ACCENT);
        show_count_line(s_warn_lbl, tz_line, lv_color_hex(0xFF8A80));
        show_count_line(s_fail_lbl, fail_line, lv_color_hex(0xFF8A80));
        if (s_done_row && lv_obj_is_valid(s_done_row)) {
            lv_obj_remove_flag(s_done_row, LV_OBJ_FLAG_HIDDEN);
        }
        show_steps_panel();
    }
    free(done);
}

/* One snapshot for the whole batch, so single and multi provision
 * write the same Control home even if the page changes mid-run. */
static void snapshot_control_home(char *id, size_t id_len, char *name, size_t name_len)
{
    id[0] = '\0';
    name[0] = '\0';
    rmaker_data_lock();
    rmaker_data_scope_t scope = rmaker_data_get_scope();
    const char *hid = rmaker_data_get_scope_home_id();
    const char *hname = rmaker_data_get_scope_home_name();
    if ((scope == RMAKER_DATA_SCOPE_HOME || scope == RMAKER_DATA_SCOPE_ROOM) &&
            hid && hid[0]) {
        snprintf(id, id_len, "%s", hid);
        snprintf(name, name_len, "%s", (hname && hname[0]) ? hname : "Home");
    }
    rmaker_data_unlock();
}

static bool provision_cancelled(void)
{
    return atomic_load(&s_cancel);
}

static void prov_once(prov_job_t *job)
{
    prov_done_t *done = calloc(1, sizeof(*done));
    char home_id[96] = {0};
    char home_name[128] = {0};
    snapshot_control_home(home_id, sizeof(home_id), home_name, sizeof(home_name));
    char ok_nodes[APP_PROVISION_SCAN_MAX][64];
    int ok_n = 0;
    if (job && done) {
        done->gen = job->gen;
        for (size_t i = 0; i < job->count; i++) {
            if (provision_cancelled()) {
                done->cancelled = true;
                break;
            }
            char msg[96];
            const app_provision_peer_t *peer = &job->peers[i];
            const char *who = peer->name[0] ? peer->name : peer->addr;
            snprintf(msg, sizeof(msg), "Provisioning %u/%u: %s",
                     (unsigned)(i + 1), (unsigned)job->count, who);
            app_provision_host_notify(msg);
            app_provision_host_notify("provstep:reset");

            app_provision_params_t params = {
                .selected_peer = peer,
                .use_controller_wifi = true,
                .home_group_id = home_id[0] ? home_id : NULL,
                .home_group_name = home_name[0] ? home_name : NULL,
                .is_cancelled = provision_cancelled,
            };
            app_provision_result_t result = {0};
            esp_err_t err = app_provision_run(&params, &result);
            if (err == ESP_OK && result.node_id && result.node_id[0] &&
                    ok_n < APP_PROVISION_SCAN_MAX) {
                snprintf(ok_nodes[ok_n], sizeof(ok_nodes[0]), "%s", result.node_id);
                ok_n++;
            }
            free(result.node_id);
            if (err == ESP_OK) {
                done->ok++;
                if (result.timezone_failed) {
                    done->tz_warn++;
                }
            } else {
                done->fail++;
                if (provision_cancelled()) {
                    done->cancelled = true;
                    break;
                }
            }
        }
        /* The next device's BLE session starts immediately after the
         * previous GroupID write, and that write does not survive the
         * first node's STA reboot. Replay once every session is closed. */
        if (!provision_cancelled()) {
            for (int n = 0; n < ok_n; n++) {
                if (provision_cancelled()) {
                    break;
                }
                esp_err_t gerr = app_provision_set_home_group(
                    ok_nodes[n], home_id[0] ? home_id : NULL, home_name[0] ? home_name : NULL);
                if (gerr != ESP_OK) {
                    ESP_LOGE(TAG, "GroupID replay failed for %s: %s",
                             ok_nodes[n], esp_err_to_name(gerr));
                    if (done->ok > 0) {
                        done->ok--;
                    }
                    done->fail++;
                }
            }
        }
    }
    /* One cache refresh for the whole batch. Control and Devices paint
     * from that cache, so a later visit does not need Reload. */
    if (done && done->ok > 0) {
        ESP_LOGI(TAG, "provision batch done, reload (%d ok)", done->ok);
        ui_prefetch_kick();
    }
    free(job);
    bsp_display_lock(0);
    if (lv_async_call(on_prov_done, done) != LV_RESULT_OK) {
        on_prov_done(done);
    }
    bsp_display_unlock();
}

/* Scan and provision share one PSRAM stack. A fresh 20 KB internal stack
 * for Provision failed once internal RAM was fragmented, which showed
 * "Couldn't start provisioning" without ever opening BLE.
 * Safe with CONFIG_SPIRAM_XIP_FROM_PSRAM (Tab5 default): flash ops keep
 * the cache up under a PSRAM stack. TLS and esp_wifi_remote stay on the
 * IDF drivers. */
static void prov_worker(void *arg)
{
    (void)arg;
    app_provision_host_set(&s_host);
    for (;;) {
        prov_work_t msg = {0};
        if (xQueueReceive(s_prov_q, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (msg.kind == 1) {
            scan_once(msg.gen);
        } else if (msg.kind == 2) {
            prov_once(msg.job);
        }
    }
}

static bool ensure_prov_worker(void)
{
    if (s_prov_q) {
        return true;
    }
    s_prov_q = xQueueCreate(2, sizeof(prov_work_t));
    if (!s_prov_q) {
        return false;
    }
    if (xTaskCreatePinnedToCoreWithCaps(prov_worker, "prov_work", 20480, NULL, 5, NULL,
                                        tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "provision worker failed, internal free %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        vQueueDelete(s_prov_q);
        s_prov_q = NULL;
        return false;
    }
    return true;
}

static void on_rescan(lv_event_t *e)
{
    (void)e;
    if (s_scanning || s_provisioning) {
        return;
    }
    start_scan();
}

static void select_all_async(void *unused)
{
    (void)unused;
    if (!s_screen || !lv_obj_is_valid(s_screen)) {
        return;
    }
    bool all = s_peer_count > 0 && selected_count() == s_peer_count;
    for (size_t i = 0; i < s_peer_count; i++) {
        s_selected[i] = !all;
    }
    rebuild_list();
    refresh_buttons();
}

static void on_select_all(lv_event_t *e)
{
    (void)e;
    if (s_scanning || s_provisioning || s_peer_count < 2) {
        return;
    }
    lv_async_call(select_all_async, NULL);
}

static void on_provision(lv_event_t *e)
{
    (void)e;
    if (s_scanning || s_provisioning || s_worker_busy) {
        return;
    }
    char ssid[33];
    if (!controller_ssid(ssid, sizeof(ssid))) {
        set_page_status("Connect this controller to Wi-Fi first.");
        return;
    }
    prov_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        return;
    }
    for (size_t i = 0; i < s_peer_count; i++) {
        if (!s_selected[i]) {
            continue;
        }
        job->peers[job->count++] = s_peers[i];
    }
    if (job->count == 0) {
        free(job);
        set_page_status("Select a device to provision.");
        return;
    }
    s_gen++;
    job->gen = s_gen;
    s_cancel = false;
    s_provisioning = true;
    s_worker_busy = true;
    screen_idle_hold();
    reset_steps();
    set_page_status("Provisioning...");
    refresh_buttons();
    prov_work_t msg = { .kind = 2, .job = job };
    if (!ensure_prov_worker() || xQueueSend(s_prov_q, &msg, 0) != pdTRUE) {
        ESP_LOGE(TAG, "provision not queued, internal free %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        s_provisioning = false;
        s_worker_busy = false;
        screen_idle_release();
        free(job);
        set_page_status("Couldn't start provisioning.");
        refresh_buttons();
    }
}

static void cancel_pending_prompt(void)
{
    host_answer_t ans = { .err = ESP_FAIL };
    if (s_ans_q) {
        xQueueOverwrite(s_ans_q, &ans);
    }
    close_modal();
}

static void on_screen_deleted(lv_event_t *e)
{
    if (lv_event_get_target_obj(e) != s_screen) {
        return;
    }
    s_cancel = true;
    s_gen++;
    cancel_pending_prompt();
    s_screen = NULL;
    s_list = NULL;
    s_page_status = NULL;
    s_rescan_btn = NULL;
    s_all_btn = NULL;
    s_all_lbl = NULL;
    s_prov_btn = NULL;
    s_prov_lbl = NULL;
    s_action_bar = NULL;
    s_steps = NULL;
    s_success = NULL;
    s_warn_lbl = NULL;
    s_fail_lbl = NULL;
    s_done_row = NULL;
    s_done_btn = NULL;
    s_home_btn = NULL;
    for (int i = 0; i < 3; i++) {
        s_step_dot[i] = NULL;
        s_step_lbl[i] = NULL;
    }
}

static void on_steps_done(lv_event_t *e)
{
    (void)e;
    hide_steps_panel();
    start_scan();
}

static void on_steps_home(lv_event_t *e)
{
    (void)e;
    ui_show_home();
}

static void on_back(lv_event_t *e)
{
    (void)e;
    ui_show_home();
}

static lv_obj_t *make_action_btn(lv_obj_t *parent, const char *text, lv_event_cb_t cb, bool accent)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, accent ? 240 : 180, 64);
    lv_obj_set_style_radius(btn, 16, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_border_width(btn, accent ? 0 : 1, 0);
    lv_obj_set_style_border_color(btn, UI_COLOR_BORDER, 0);
    lv_obj_set_style_bg_color(btn, accent ? UI_COLOR_ACCENT : UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_color(btn, accent ? lv_color_hex(0x9CC4FF) : UI_COLOR_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, accent ? lv_color_hex(0x0B0E14) : UI_COLOR_TEXT, 0);
    lv_obj_center(lbl);
    return btn;
}

static void build_add_screen(void)
{
    s_screen = lv_obj_create(NULL);
    ui_theme_apply_root(s_screen);
    ui_theme_add_accent_strip(s_screen, UI_COLOR_ACCENT);
    lv_obj_add_event_cb(s_screen, on_screen_deleted, LV_EVENT_DELETE, NULL);

    ui_status_bar_create(s_screen, "Home  >  Add device");

    lv_obj_t *header = lv_obj_create(s_screen);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, LV_PCT(100), 96);
    lv_obj_align(header, LV_ALIGN_TOP_LEFT, 0, 64);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(header, 20, 0);
    lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    ui_theme_make_back_btn(header, on_back);

    lv_obj_t *titles = lv_obj_create(header);
    lv_obj_remove_style_all(titles);
    lv_obj_set_height(titles, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(titles, 1);
    lv_obj_set_flex_flow(titles, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(titles, 4, 0);
    lv_obj_remove_flag(titles, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(titles);
    lv_label_set_text(title, "Add device");
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_32, 0);

    s_page_status = lv_label_create(titles);
    lv_label_set_text(s_page_status, "Scanning for devices...");
    lv_label_set_long_mode(s_page_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_page_status, LV_PCT(100));
    lv_obj_set_style_text_color(s_page_status, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(s_page_status, &lv_font_montserrat_24, 0);

    s_list = lv_obj_create(s_screen);
    lv_obj_set_size(s_list, LV_PCT(100), 400);
    lv_obj_align(s_list, LV_ALIGN_TOP_LEFT, 0, 176);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(s_list, 16, 0);
    lv_obj_set_style_border_color(s_list, UI_COLOR_BORDER, 0);
    lv_obj_set_style_border_width(s_list, 1, 0);
    lv_obj_set_style_pad_all(s_list, 12, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_list, 12, 0);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_AUTO);

    s_steps = lv_obj_create(s_screen);
    lv_obj_set_size(s_steps, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(s_steps, 860, 0);
    lv_obj_align(s_steps, LV_ALIGN_CENTER, 0, 70);
    lv_obj_set_style_bg_opa(s_steps, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_steps, 0, 0);
    lv_obj_set_style_pad_all(s_steps, 12, 0);
    lv_obj_set_style_pad_row(s_steps, 28, 0);
    lv_obj_set_flex_flow(s_steps, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_steps, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(s_steps, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_steps, LV_OBJ_FLAG_HIDDEN);

    for (int i = 0; i < 3; i++) {
        lv_obj_t *row = lv_obj_create(s_steps);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_SIZE_CONTENT, 64);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 20, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        s_step_dot[i] = lv_obj_create(row);
        lv_obj_set_size(s_step_dot[i], 52, 52);
        lv_obj_set_style_radius(s_step_dot[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(s_step_dot[i], LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_color(s_step_dot[i], UI_COLOR_TEXT_FAINT, 0);
        lv_obj_set_style_border_width(s_step_dot[i], 2, 0);
        lv_obj_set_style_pad_all(s_step_dot[i], 0, 0);
        lv_obj_remove_flag(s_step_dot[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *mark = lv_label_create(s_step_dot[i]);
        lv_label_set_text(mark, "");
        lv_obj_set_style_text_font(mark, &lv_font_montserrat_24, 0);
        lv_obj_center(mark);

        s_step_lbl[i] = lv_label_create(row);
        lv_label_set_text(s_step_lbl[i], s_step_text[i]);
        lv_obj_set_style_text_font(s_step_lbl[i], &lv_font_montserrat_32, 0);
        lv_obj_set_style_text_color(s_step_lbl[i], UI_COLOR_TEXT_DIM, 0);
    }

    lv_obj_t *result = lv_obj_create(s_steps);
    lv_obj_remove_style_all(result);
    lv_obj_set_size(result, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(result, 760, 0);
    lv_obj_set_style_margin_top(result, 8, 0);
    lv_obj_set_flex_flow(result, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(result, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(result, 8, 0);
    lv_obj_remove_flag(result, LV_OBJ_FLAG_SCROLLABLE);

    s_success = lv_label_create(result);
    lv_label_set_text(s_success, "");
    lv_label_set_long_mode(s_success, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_max_width(s_success, 760, 0);
    lv_obj_set_style_text_font(s_success, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(s_success, UI_COLOR_ACCENT, 0);
    lv_obj_add_flag(s_success, LV_OBJ_FLAG_HIDDEN);

    s_warn_lbl = lv_label_create(result);
    lv_label_set_text(s_warn_lbl, "");
    lv_label_set_long_mode(s_warn_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_max_width(s_warn_lbl, 760, 0);
    lv_obj_set_style_text_font(s_warn_lbl, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(s_warn_lbl, lv_color_hex(0xFF8A80), 0);
    lv_obj_add_flag(s_warn_lbl, LV_OBJ_FLAG_HIDDEN);

    s_fail_lbl = lv_label_create(result);
    lv_label_set_text(s_fail_lbl, "");
    lv_label_set_long_mode(s_fail_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_max_width(s_fail_lbl, 760, 0);
    lv_obj_set_style_text_font(s_fail_lbl, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(s_fail_lbl, lv_color_hex(0xFF8A80), 0);
    lv_obj_add_flag(s_fail_lbl, LV_OBJ_FLAG_HIDDEN);

    s_done_row = lv_obj_create(s_steps);
    lv_obj_remove_style_all(s_done_row);
    lv_obj_set_size(s_done_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_done_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_done_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_done_row, 16, 0);
    lv_obj_set_style_margin_top(s_done_row, 28, 0);
    lv_obj_remove_flag(s_done_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_done_row, LV_OBJ_FLAG_HIDDEN);
    s_done_btn = make_action_btn(s_done_row, "Continue", on_steps_done, true);
    s_home_btn = make_action_btn(s_done_row, "Home", on_steps_home, false);

    lv_obj_t *bar = lv_obj_create(s_screen);
    s_action_bar = bar;
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, LV_PCT(100), 80);
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(bar, 12, 0);

    s_rescan_btn = make_action_btn(bar, "Rescan", on_rescan, false);
    s_all_btn = make_action_btn(bar, "Select all", on_select_all, false);
    s_all_lbl = lv_obj_get_child(s_all_btn, 0);
    lv_obj_add_flag(s_all_btn, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *spacer = lv_obj_create(bar);
    lv_obj_remove_style_all(spacer);
    lv_obj_set_flex_grow(spacer, 1);
    lv_obj_set_height(spacer, 1);

    s_prov_btn = make_action_btn(bar, "Provision", on_provision, true);
    s_prov_lbl = lv_obj_get_child(s_prov_btn, 0);
}

void provision_host_ui_register(void)
{
    if (!s_ans_q) {
        s_ans_q = xQueueCreate(1, sizeof(host_answer_t));
    }
}

void ui_show_add_device(void)
{
    provision_host_ui_register();
    ui_set_settings_back(ui_show_add_device);
    bsp_display_lock(0);
    if (!s_screen || !lv_obj_is_valid(s_screen)) {
        build_add_screen();
        ui_nav_load(s_screen);
        bsp_display_unlock();
        start_scan();
        return;
    }
    ui_nav_load(s_screen);
    bsp_display_unlock();
}

#else /* !CONFIG_EXAMPLE_RM_PROVISION_ENABLE */

void provision_host_ui_register(void)
{
}

void ui_show_add_device(void)
{
}

#endif /* CONFIG_EXAMPLE_RM_PROVISION_ENABLE */
