#include "screen_welcome.h"
#include "ui.h"

#include "lvgl.h"
#include "esp_log.h"

static const char *TAG = "ui_welcome";

/* Full-screen RGB565, 1280x720. Aligned by the asset's assembly source. */
extern const uint8_t welcome_home_rgb565_start[];

static const lv_image_dsc_t s_welcome_img = {
    .header.magic = LV_IMAGE_HEADER_MAGIC,
    .header.cf = LV_COLOR_FORMAT_RGB565,
    .header.flags = 0,
    .header.w = 1280,
    .header.h = 720,
    .header.stride = 1280 * 2,
    .data_size = 1280 * 720 * 2,
    .data = welcome_home_rgb565_start,
};

static lv_obj_t *s_overlay;
static lv_timer_t *s_timer;

static void finish_welcome(lv_timer_t *t)
{
    (void)t;
    s_timer = NULL;
    if (s_overlay && lv_obj_is_valid(s_overlay)) {
        lv_obj_delete(s_overlay);
    }
    s_overlay = NULL;
    ESP_LOGI(TAG, "welcome done");
    ui_show_home();
}

bool ui_welcome_is_active(void)
{
    return s_overlay && lv_obj_is_valid(s_overlay);
}

void ui_welcome_show(void)
{
    if (s_overlay && lv_obj_is_valid(s_overlay)) return;

    s_overlay = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(0x050811), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_overlay, 0, 0);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_move_foreground(s_overlay);

    lv_obj_t *img = lv_image_create(s_overlay);
    lv_image_set_src(img, &s_welcome_img);
    lv_obj_center(img);
    lv_obj_remove_flag(img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(img, LV_OBJ_FLAG_SCROLLABLE);

    if (s_timer) lv_timer_delete(s_timer);
    s_timer = lv_timer_create(finish_welcome, 2000, NULL);
    if (s_timer) lv_timer_set_repeat_count(s_timer, 1);

    lv_display_trigger_activity(NULL);
    ESP_LOGI(TAG, "welcome");
}
