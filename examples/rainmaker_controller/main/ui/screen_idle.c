/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Screen-idle / tap-to-wake.
 *
 * Today's energy savings: backlight off via app_brightness PWM.
 * That eliminates the LED current — by far the biggest contributor to
 * heat / battery drain on Tab5 (~150-300 mA depending on brightness).
 *
 * Future work for additional savings (rough order of impact):
 *   1. Disable the LCD panel via esp_lcd_panel_disp_on_off(panel, false)
 *      to stop the DSI stream and panel-controller logic while asleep.
 *      Blocked on the upstream M5Tab5 BSP exposing a panel-handle
 *      accessor (analogous to the existing bsp_display_get_touch_handle).
 *      Worth a small upstream MR.
 *   2. Pause LVGL refresh ticking while asleep so the P4 isn't doing
 *      full-frame DMA writes into a black screen at 30 Hz. lvgl_port
 *      doesn't expose a clean pause/resume yet; would need either a
 *      port patch or removing/re-adding the disp.
 *   3. Drop CPU frequency on the P4 (DFS) while asleep.
 *   4. Light-sleep on the C6 between MQTT keepalives — needs a careful
 *      look at MQTT keepalive timing + esp-hosted RPC tolerance.
 *   5. Eventually: P4 deep sleep with GT911 INT or RTC alarm wake.
 */

#include "screen_idle.h"
#include "screen_welcome.h"
#include "app_brightness.h"

#include "lvgl.h"
#include "bsp/m5stack_tab5.h"
#include "esp_log.h"
#include "nvs.h"

static const char *TAG           = "screen_idle";
static const char *NVS_NAMESPACE = "ui";
static const char *NVS_KEY       = "scr_timeout";

static uint32_t       s_timeout_s = 60;      /* default 1 min; 0 = always on */
static bool           s_sleeping  = false;
static bool           s_hold      = false;   /* provisioning: don't count idle */
static lv_obj_t      *s_overlay   = NULL;
static lv_timer_t    *s_timer     = NULL;
/* While the "Tap to wake" hint is showing (the first ~2 s of sleep),
 * the backlight is still on so the user can read it. After this timer
 * fires we drop brightness to 0 — that's the actual sleep state. */
static lv_timer_t    *s_dim_timer = NULL;
#define IDLE_HINT_VISIBLE_MS  2000

static void wake_now(void);

/* The overlay's only job is to swallow the first tap. Any tap fires this,
 * regardless of underlying widget. */
static void on_overlay_pressed(lv_event_t *e)
{
    (void)e;
    wake_now();
}

/* Fires once, IDLE_HINT_VISIBLE_MS after enter_sleep(). At this point we
 * actually drop the backlight to 0 — the hint has been visible long
 * enough; if the user hasn't tapped, they're not looking. */
static void on_dim_timer(lv_timer_t *t)
{
    bsp_display_brightness_set(0);
    lv_timer_delete(t);
    s_dim_timer = NULL;
}

static void enter_sleep(void)
{
    if (s_sleeping) return;
    s_sleeping = true;

    /* Overlay does double duty:
     *   1. While the hint is visible: dimmed background + "Tap to wake"
     *      label, drawn on top of whatever screen is active.
     *   2. After the dim timer fires (backlight off): invisible click
     *      surface that swallows the wake tap so it doesn't activate
     *      the underlying widget. */
    s_overlay = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_align(s_overlay, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_70, 0);
    lv_obj_set_style_border_width(s_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_overlay, 0, 0);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, on_overlay_pressed, LV_EVENT_PRESSED, NULL);

    /* "Tap to wake" hint, briefly visible before the backlight cuts. */
    lv_obj_t *hint = lv_label_create(s_overlay);
    lv_label_set_text(hint, "Tap to wake");
    lv_obj_set_style_text_color(hint, lv_color_white(), 0);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_opa(hint, LV_OPA_80, 0);
    lv_obj_center(hint);

    /* Backlight stays on for the hint window; drops to 0 when the
     * timer fires. The timer is one-shot and self-deletes. */
    s_dim_timer = lv_timer_create(on_dim_timer, IDLE_HINT_VISIBLE_MS, NULL);
    if (s_dim_timer) lv_timer_set_repeat_count(s_dim_timer, 1);

    ESP_LOGI(TAG, "sleep (idle %u s) — hint visible for %d ms",
             (unsigned)s_timeout_s, IDLE_HINT_VISIBLE_MS);
}

static void wake_now(void)
{
    if (!s_sleeping) return;
    s_sleeping = false;

    /* If we're still in the hint window, the dim timer hasn't fired yet
     * — cancel it so we don't drop brightness right after restoring it. */
    if (s_dim_timer) {
        lv_timer_delete(s_dim_timer);
        s_dim_timer = NULL;
    }

    /* Backlight stays off until the welcome frame is in the framebuffer.
     * Restoring brightness first paints whatever screen was underneath
     * (usually Home) for a moment, and the welcome only appears after. */
    bsp_display_brightness_set(0);
    ui_welcome_show();
    /* Draw welcome while the panel is still dark. The sleep overlay is
     * the object whose PRESSED handler we are in, so it has to go with
     * delete_async; welcome is already the topmost opaque layer. */
    lv_refr_now(NULL);
    if (s_overlay) {
        lv_obj_delete_async(s_overlay);
        s_overlay = NULL;
    }
    app_brightness_set(app_brightness_get());
    ESP_LOGI(TAG, "wake");
}

static void on_idle_timer(lv_timer_t *t)
{
    (void)t;
    if (s_timeout_s == 0) return;       /* disabled */
    if (s_sleeping)        return;      /* tap-to-wake handles the wake side */
    if (s_hold)            return;      /* countdown restarts on release */

    uint32_t inactive_ms = lv_display_get_inactive_time(NULL);
    if (inactive_ms >= s_timeout_s * 1000U) {
        enter_sleep();
    }
}

void screen_idle_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, NVS_KEY, &s_timeout_s);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "init: timeout=%u s", (unsigned)s_timeout_s);

    /* 1 Hz check — the human-perceptible granularity for "screen has been
     * idle long enough to dim". Cheap; LVGL processes timer ticks under
     * its own task. */
    s_timer = lv_timer_create(on_idle_timer, 1000, NULL);
    if (!s_timer) ESP_LOGE(TAG, "lv_timer_create failed");
}

uint32_t screen_idle_get_timeout(void) { return s_timeout_s; }

void screen_idle_set_timeout(uint32_t seconds)
{
    s_timeout_s = seconds;

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u32(h, NVS_KEY, s_timeout_s);
        nvs_commit(h);
        nvs_close(h);
    }

    /* If the user disables the feature while we're asleep, wake the
     * screen immediately so they can actually see what they just did. */
    if (s_timeout_s == 0 && s_sleeping) {
        wake_now();
    }
    ESP_LOGI(TAG, "set: %u s", (unsigned)s_timeout_s);
}

void screen_idle_hold(void)
{
    s_hold = true;
    lv_display_trigger_activity(NULL);
    ESP_LOGI(TAG, "hold");
}

void screen_idle_release(void)
{
    s_hold = false;
    /* The idle clock starts at this success or failure, not at the last
     * touch from before the hold. */
    lv_display_trigger_activity(NULL);
    ESP_LOGI(TAG, "release");
}
