#include "ui.h"
#include "ui_nav.h"
#include "theme.h"
#include "prov_panel.h"
#include "esp_log.h"
#include "bsp/m5stack_tab5.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "ui_prov";

/* Landscape canvas is 1280x720 with 24 px root padding. 420 px is the
 * largest QR that still leaves room for the title and the scan prompt. */
#define PROV_QR_PX 420

static lv_obj_t *s_screen = NULL;
static lv_obj_t *s_qr_frame = NULL;
static lv_obj_t *s_qr = NULL;
static lv_obj_t *s_title = NULL;
static lv_obj_t *s_name = NULL;
static lv_obj_t *s_pop = NULL;
static lv_obj_t *s_status = NULL;
static char      s_painted_qr[256];

static bool provision_is_active(void)
{
    return s_screen && lv_obj_is_valid(s_screen) && lv_screen_active() == s_screen;
}

static void set_hidden(lv_obj_t *obj, bool hidden)
{
    if (!obj) return;
    if (hidden) lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

static void paint_setup(void)
{
    if (!s_screen || !lv_obj_is_valid(s_screen)) return;

    ui_prov_setup_t st;
    ui_prov_panel_get_setup(&st);

    if (st.timed_out) {
        lv_label_set_text(s_title, "Setup timed out");
        lv_label_set_text(s_name, "Reboot the device to provision again");
        lv_label_set_text(s_pop, "");
        lv_label_set_text(s_status, "BLE provisioning closed after timeout");
        set_hidden(s_qr_frame, true);
        set_hidden(s_name, false);
        set_hidden(s_pop, true);
        s_painted_qr[0] = '\0';
        return;
    }

    lv_label_set_text(s_title, "Set up this device");
    if (st.dev_name[0]) {
        char buf[64];
        snprintf(buf, sizeof(buf), "Name: %s", st.dev_name);
        lv_label_set_text(s_name, buf);
        set_hidden(s_name, false);
    } else {
        set_hidden(s_name, true);
    }
    if (st.pop[0]) {
        char buf[40];
        snprintf(buf, sizeof(buf), "PoP: %s", st.pop);
        lv_label_set_text(s_pop, buf);
        set_hidden(s_pop, false);
    } else {
        set_hidden(s_pop, true);
    }

    if (st.link_down) {
        lv_label_set_text(s_status,
                          "Couldn't join Wi-Fi. Scan the QR code again with the ESP RainMaker app.");
    } else if (st.joining) {
        if (st.ssid[0]) {
            char buf[80];
            snprintf(buf, sizeof(buf), "Joining %s...", st.ssid);
            lv_label_set_text(s_status, buf);
        } else {
            lv_label_set_text(s_status, "Joining Wi-Fi...");
        }
    } else {
        lv_label_set_text(s_status,
                          "Please use the ESP RainMaker app to scan the QR code "
                          "and provision this device.");
    }

    if (st.qr[0]) {
        set_hidden(s_qr_frame, false);
        if (strcmp(s_painted_qr, st.qr) != 0) {
            lv_qrcode_update(s_qr, st.qr, strlen(st.qr));
            strlcpy(s_painted_qr, st.qr, sizeof(s_painted_qr));
        }
    } else {
        set_hidden(s_qr_frame, true);
        s_painted_qr[0] = '\0';
    }
}

static void on_setup_changed(void)
{
    paint_setup();
}

static void on_screen_deleted(lv_event_t *e)
{
    if (lv_event_get_target_obj(e) != s_screen) return;
    ui_prov_panel_unsubscribe(on_setup_changed);
    s_screen = NULL;
    s_qr_frame = NULL;
    s_qr = NULL;
    s_title = NULL;
    s_name = NULL;
    s_pop = NULL;
    s_status = NULL;
    s_painted_qr[0] = '\0';
}

static lv_obj_t *make_center_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, color, 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(lbl, 860);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(lbl, "");
    return lbl;
}

static void build_provision(void)
{
    s_screen = lv_obj_create(NULL);
    ui_theme_apply_root(s_screen);
    lv_obj_set_style_pad_all(s_screen, 24, 0);
    lv_obj_add_event_cb(s_screen, on_screen_deleted, LV_EVENT_DELETE, NULL);

    lv_obj_t *col = lv_obj_create(s_screen);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(col, 10, 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

    s_title = make_center_label(col, &lv_font_montserrat_32, UI_COLOR_TEXT);

    s_qr_frame = lv_obj_create(col);
    lv_obj_remove_style_all(s_qr_frame);
    lv_obj_set_size(s_qr_frame, PROV_QR_PX + 24, PROV_QR_PX + 24);
    lv_obj_set_style_bg_color(s_qr_frame, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(s_qr_frame, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_qr_frame, 16, 0);
    lv_obj_set_style_pad_all(s_qr_frame, 12, 0);
    lv_obj_remove_flag(s_qr_frame, LV_OBJ_FLAG_SCROLLABLE);

    s_qr = lv_qrcode_create(s_qr_frame);
    lv_qrcode_set_size(s_qr, PROV_QR_PX);
    lv_qrcode_set_dark_color(s_qr, lv_color_hex(0x000000));
    lv_qrcode_set_light_color(s_qr, lv_color_hex(0xFFFFFF));
    lv_obj_center(s_qr);

    s_name = make_center_label(col, &lv_font_montserrat_20, UI_COLOR_TEXT_DIM);
    s_pop = make_center_label(col, &lv_font_montserrat_20, UI_COLOR_TEXT_DIM);
    s_status = make_center_label(col, &lv_font_montserrat_20, UI_COLOR_ACCENT);

    ui_prov_panel_subscribe(on_setup_changed);
    paint_setup();
}

void ui_show_provision(void)
{
    bsp_display_lock(0);
    if (!s_screen || !lv_obj_is_valid(s_screen)) build_provision();
    else paint_setup();
    ui_nav_load(s_screen);
    bsp_display_unlock();
    ESP_LOGI(TAG, "setup screen");
}

void ui_route_network_phase(void)
{
    static bool routing;
    if (routing) return;

    ui_prov_route_t route = ui_prov_panel_route();
    bool on_setup = provision_is_active();
    bool on_boot = ui_splash_is_active() || ui_home_is_active();

    if (route == UI_PROV_ROUTE_SETUP && !on_setup && on_boot) {
        routing = true;
        ESP_LOGI(TAG, "route -> setup");
        ui_show_provision();
        routing = false;
    } else if (route == UI_PROV_ROUTE_HOME && (on_setup || ui_splash_is_active())) {
        routing = true;
        ESP_LOGI(TAG, "route -> home");
        ui_show_home();
        routing = false;
    }
}
