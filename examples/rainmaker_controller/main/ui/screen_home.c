#include "ui.h"
#include "ui_nav.h"
#include "ui_prefetch.h"
#include "theme.h"
#include "icons.h"
#include "status_bar.h"
#include "logos.h"
#include "user_profile.h"
#include "esp_log.h"
#include "esp_rmaker_utils.h"
#include "bsp/m5stack_tab5.h"
#include <time.h>

LV_FONT_DECLARE(ui_font_name_32);

static const char *TAG = "ui_home";

#define SCENES_ACCENT     lv_color_hex(0xFFB443)   // warm amber
#define DEVICES_ACCENT    lv_color_hex(0x4FC3F7)   // sky blue
#define SCHEDULES_ACCENT  lv_color_hex(0x66BB6A)   // green
#define CONTROL_ACCENT    lv_color_hex(0xE91E63)   // pink/magenta

/* When CONFIG_EXAMPLE_RM_UI_PERSIST_SCREENS is enabled these
 * survive across navigations and the screen is built once. The DELETE
 * event handler nulls them so a destroyed-then-reshown screen (e.g.
 * persistence disabled) rebuilds cleanly. */
static lv_obj_t *s_screen        = NULL;
static lv_obj_t *s_greeting_lbl  = NULL;
static lv_obj_t *s_home_subtitle = NULL;

/* Nickname from GET /v1/user2 field "name". user_name is the login
 * id (email or phone) and stays off this line. */
static const char *home_nickname(void)
{
    user_profile_snapshot_t p;
    user_profile_get(&p);
    if (p.valid && p.name && p.name[0]) return p.name;
    return "";
}

static void home_subtitle_async_refresh(void *unused)
{
    (void)unused;
    if (!s_home_subtitle || !lv_obj_is_valid(s_home_subtitle)) return;
    const char *nick = home_nickname();
    lv_label_set_text(s_home_subtitle, nick);
    if (nick[0]) lv_obj_remove_flag(s_home_subtitle, LV_OBJ_FLAG_HIDDEN);
    else         lv_obj_add_flag(s_home_subtitle, LV_OBJ_FLAG_HIDDEN);
}

// Fires from rmaker_data's worker task; hop to LVGL.
static void on_user_profile_changed(void *user_data)
{
    (void)user_data;
    bsp_display_lock(0);
    lv_async_call(home_subtitle_async_refresh, NULL);
    bsp_display_unlock();
}

static void on_home_screen_deleted(lv_event_t *e)
{
    /* Guard against a stale handler firing for a previous incarnation of
     * the screen (can happen if persistence is disabled and the user
     * navigates Home→Other→Home faster than the auto_del takes effect). */
    if (lv_event_get_target_obj(e) != s_screen) return;
    user_profile_subscribe(NULL, NULL);
    s_home_subtitle = NULL;
    s_greeting_lbl  = NULL;
    s_screen        = NULL;
}

// Time-of-day greeting based on local time. Falls back to a neutral
// "Welcome" until SNTP has synced (esp_rmaker_time_check() returns true)
// — without the gate we'd happily greet "Good Morning" at the boot-time
// 1970-01-01 03:30 IST that an un-synced clock reports.
static const char *greeting_for_now(void)
{
    if (!esp_rmaker_time_check()) return "Welcome";
    time_t    now;
    struct tm tm_local;
    time(&now);
    localtime_r(&now, &tm_local);
    int h = tm_local.tm_hour;
    if (h <  5) return "Good Night";
    if (h < 12) return "Good Morning";
    if (h < 17) return "Good Afternoon";
    if (h < 21) return "Good Evening";
    return "Good Night";
}

static void on_scenes_clicked(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "open scenes");
    ui_show_scenes();
}

static void on_devices_clicked(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "open devices");
    ui_show_devices();
}

static void on_schedules_clicked(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "open schedules");
    ui_show_schedules();
}

static void on_control_clicked(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "open control");
    ui_show_control();
}

static lv_obj_t *make_card(lv_obj_t *parent, const char *icon, const char *title,
                          const char *subtitle, lv_color_t accent, lv_event_cb_t cb)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, LV_PCT(100), LV_PCT(100));
    ui_theme_style_color_tile(card, accent);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *icon_lbl = lv_label_create(card);
    lv_label_set_text(icon_lbl, icon);
    lv_obj_set_style_text_color(icon_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(icon_lbl, UI_ICON_FONT_L, 0);
    lv_obj_align(icon_lbl, LV_ALIGN_TOP_RIGHT, 0, 0);

    lv_obj_t *title_lbl = lv_label_create(card);
    lv_label_set_text(title_lbl, title);
    lv_obj_set_style_text_color(title_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(title_lbl, &lv_font_montserrat_32, 0);
    lv_obj_set_style_pad_top(title_lbl, 0, 0);

    lv_obj_t *sub_lbl = lv_label_create(card);
    lv_label_set_text(sub_lbl, subtitle);
    lv_obj_set_style_text_color(sub_lbl, lv_color_hex(0xC9D0DD), 0);
    lv_obj_set_style_text_font(sub_lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_pad_top(sub_lbl, 4, 0);

    return card;
}

static void build_home(void)
{
    s_screen = lv_obj_create(NULL);
    ui_theme_apply_root(s_screen);
    ui_theme_add_accent_strip(s_screen, UI_COLOR_HOME);

    ui_status_bar_create_ex(s_screen, "Home", true);

    /* Greeting on the first line, nickname (user2 "name") on the next. */
    lv_obj_t *greet_row = lv_obj_create(s_screen);
    lv_obj_remove_style_all(greet_row);
    lv_obj_set_width(greet_row, LV_PCT(100));
    lv_obj_set_height(greet_row, LV_SIZE_CONTENT);
    /* Clear of the 56 px status bar, and still above the card row. */
    lv_obj_align(greet_row, LV_ALIGN_TOP_LEFT, 0, 112);
    lv_obj_set_flex_flow(greet_row, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(greet_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(greet_row, 4, 0);
    lv_obj_remove_flag(greet_row, LV_OBJ_FLAG_SCROLLABLE);

    s_greeting_lbl = lv_label_create(greet_row);
    lv_obj_set_style_text_color(s_greeting_lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(s_greeting_lbl, &lv_font_montserrat_48, 0);

    s_home_subtitle = lv_label_create(greet_row);
    lv_label_set_text(s_home_subtitle, "");
    lv_obj_set_style_text_color(s_home_subtitle, UI_COLOR_TEXT, 0);
    /* Hiragino subset: ASCII plus common Han, so an English or Chinese
     * nickname renders in the same label. */
    lv_obj_set_style_text_font(s_home_subtitle, &ui_font_name_32, 0);
    lv_label_set_long_mode(s_home_subtitle, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_home_subtitle, LV_PCT(100));
    lv_obj_add_flag(s_home_subtitle, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_screen, on_home_screen_deleted, LV_EVENT_DELETE, NULL);
    user_profile_subscribe(on_user_profile_changed, NULL);

    // RainMaker logo footer on the bottom-left, slightly dimmed for a
    // "powered by" feel. Cards sit above it.
    lv_obj_t *logo = lv_image_create(s_screen);
    lv_image_set_src(logo, &rainmaker_logo_horizontal);
    lv_obj_align(logo, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_image_opa(logo, LV_OPA_80, 0);

    lv_obj_t *row = lv_obj_create(s_screen);
    lv_obj_remove_style_all(row);
    /* Greeting occupies the top; the logo strip reserves ~84 px at the
     * bottom. 52% fills the space between them. */
    lv_obj_set_size(row, LV_PCT(100), LV_PCT(52));
    lv_obj_align(row, LV_ALIGN_BOTTOM_MID, 0, -84);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *control_wrap = lv_obj_create(row);
    lv_obj_remove_style_all(control_wrap);
    lv_obj_set_flex_grow(control_wrap, 1);
    lv_obj_set_height(control_wrap, LV_PCT(100));
    lv_obj_remove_flag(control_wrap, LV_OBJ_FLAG_SCROLLABLE);
    make_card(control_wrap, ICON_DEV_LIGHT, "Control", "Group control lights.",
              CONTROL_ACCENT, on_control_clicked);

    lv_obj_t *devices_wrap = lv_obj_create(row);
    lv_obj_remove_style_all(devices_wrap);
    lv_obj_set_flex_grow(devices_wrap, 1);
    lv_obj_set_height(devices_wrap, LV_PCT(100));
    lv_obj_remove_flag(devices_wrap, LV_OBJ_FLAG_SCROLLABLE);
    make_card(devices_wrap, ICON_GRID, "Devices", "Direct control",
              DEVICES_ACCENT, on_devices_clicked);

    lv_obj_t *scenes_wrap = lv_obj_create(row);
    lv_obj_remove_style_all(scenes_wrap);
    lv_obj_set_flex_grow(scenes_wrap, 1);
    lv_obj_set_height(scenes_wrap, LV_PCT(100));
    lv_obj_remove_flag(scenes_wrap, LV_OBJ_FLAG_SCROLLABLE);
    make_card(scenes_wrap, ICON_HOME, "Scenes", "Set the mood",
              SCENES_ACCENT, on_scenes_clicked);

    lv_obj_t *sched_wrap = lv_obj_create(row);
    lv_obj_remove_style_all(sched_wrap);
    lv_obj_set_flex_grow(sched_wrap, 1);
    lv_obj_set_height(sched_wrap, LV_PCT(100));
    lv_obj_remove_flag(sched_wrap, LV_OBJ_FLAG_SCROLLABLE);
    make_card(sched_wrap, ICON_CLOCK, "Schedules", "Automate",
              SCHEDULES_ACCENT, on_schedules_clicked);

    ui_nav_mark_persistent(s_screen);
}

/* Repaint widgets whose content can change between navigations even
 * when the object tree is reused: the time-of-day greeting (boot at
 * midnight, return after lunch) and the profile-driven subtitle.
 * Also reclaim the user_profile subscription — it's single-subscriber
 * and Settings/Splash steal it on their show; without re-subscribing
 * here, a persistent Home stops getting live profile updates after the
 * first navigation away. */
static void refresh_home(void)
{
    ui_status_bar_refresh_net();
    if (s_greeting_lbl) lv_label_set_text(s_greeting_lbl, greeting_for_now());
    if (s_home_subtitle && lv_obj_is_valid(s_home_subtitle)) {
        const char *nick = home_nickname();
        lv_label_set_text(s_home_subtitle, nick);
        if (nick[0]) lv_obj_remove_flag(s_home_subtitle, LV_OBJ_FLAG_HIDDEN);
        else         lv_obj_add_flag(s_home_subtitle, LV_OBJ_FLAG_HIDDEN);
    }
    user_profile_subscribe(on_user_profile_changed, NULL);
}

bool ui_home_is_active(void)
{
    return s_screen && lv_obj_is_valid(s_screen) && lv_screen_active() == s_screen;
}

void ui_show_home(void)
{
    ui_set_settings_back(ui_show_home);
    static bool s_boot_prefetch;
    if (!s_boot_prefetch) {
        s_boot_prefetch = true;
        ui_prefetch_kick();
    }
    bsp_display_lock(0);

    if (!s_screen) build_home();
    refresh_home();
    ui_nav_load(s_screen);

    bsp_display_unlock();
}
