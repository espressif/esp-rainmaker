#include "ui.h"
#include "ui_nav.h"
#include "prov_panel.h"
#include "logos.h"
#include "esp_log.h"
#include "bsp/m5stack_tab5.h"

static const char *TAG = "ui_splash";

#define SPLASH_DURATION_MS 2000
/* Network bring-up can lag the splash. Keep the logo until Wi-Fi reports
 * a phase, then hand off. Give up and show Home if that never happens. */
#define SPLASH_POLL_MS     250
#define SPLASH_MAX_POLLS   120

static lv_obj_t   *s_splash = NULL;
static lv_timer_t *s_timer  = NULL;
static int         s_polls  = 0;

bool ui_splash_is_active(void)
{
    return s_splash && lv_obj_is_valid(s_splash) && lv_screen_active() == s_splash;
}

static void on_splash_deleted(lv_event_t *e)
{
    if (lv_event_get_target_obj(e) != s_splash) return;
    if (s_timer) {
        lv_timer_t *t = s_timer;
        s_timer = NULL;
        lv_timer_delete(t);
    }
    s_splash = NULL;
}

static void on_splash_timeout(lv_timer_t *t)
{
    ui_prov_route_t route = ui_prov_panel_route();
    if (route == UI_PROV_ROUTE_WAIT && s_polls < SPLASH_MAX_POLLS) {
        s_polls++;
        if (s_polls == 1) lv_timer_set_period(t, SPLASH_POLL_MS);
        return;
    }
    s_timer = NULL;
    lv_timer_delete(t);
    if (route == UI_PROV_ROUTE_WAIT) {
        ESP_LOGI(TAG, "splash wait expired -> home");
        ui_show_home();
        return;
    }
    ESP_LOGI(TAG, "splash dismissed");
    ui_route_network_phase();
}

void ui_show_splash(void)
{
    bsp_display_lock(0);

    s_polls = 0;
    lv_obj_t *scr = lv_obj_create(NULL);
    s_splash = scr;
    lv_obj_add_event_cb(scr, on_splash_deleted, LV_EVENT_DELETE, NULL);
    // White splash to match the dark-text-on-white source artwork. The
    // home screen is dark, so the boot transition reads as "splash →
    // app" rather than "logo dropped onto a dark canvas".
    lv_obj_set_style_bg_color(scr, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *logo = lv_image_create(scr);
    lv_image_set_src(logo, &rainmaker_logo_vertical);
    lv_obj_center(logo);

    s_timer = lv_timer_create(on_splash_timeout, SPLASH_DURATION_MS, NULL);

    ui_nav_load(scr);
    bsp_display_unlock();
}
