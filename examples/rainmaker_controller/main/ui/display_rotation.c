#include "display_rotation.h"

#include "esp_log.h"
#include "nvs.h"
#include "bsp/m5stack_tab5.h"

static const char *TAG          = "ui_rot";
static const char *NVS_NAMESPACE = "ui";
static const char *NVS_KEY       = "rotation";

static lv_display_t  *s_disp     = NULL;
static display_rot_t  s_rotation = DISPLAY_ROT_90;

static lv_display_rotation_t to_lv(display_rot_t r)
{
    return (r == DISPLAY_ROT_270) ? LV_DISPLAY_ROTATION_270
                                  : LV_DISPLAY_ROTATION_90;
}

static void apply_locked(display_rot_t r)
{
    s_rotation = r;
    if (s_disp) {
        // Hold the BSP display lock while flipping the rotation — LVGL
        // invalidates the screen list and recomputes layout, so it must
        // be serialised against the LVGL render task.
        bsp_display_lock(0);
        lv_display_set_rotation(s_disp, to_lv(r));
        bsp_display_unlock();
    }
    ESP_LOGI(TAG, "rotation -> %s", r == DISPLAY_ROT_270 ? "270" : "90");
}

static esp_err_t load_from_nvs(uint8_t *out)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    err = nvs_get_u8(h, NVS_KEY, out);
    nvs_close(h);
    return err;
}

static void save_to_nvs(uint8_t v)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, NVS_KEY, v);
    nvs_commit(h);
    nvs_close(h);
}

void display_rotation_init(lv_display_t *disp)
{
    s_disp = disp;
    uint8_t v = 0;
    if (load_from_nvs(&v) == ESP_OK && (v == 0 || v == 1)) {
        apply_locked((display_rot_t)v);
    } else {
        apply_locked(DISPLAY_ROT_90);
    }
}

display_rot_t display_rotation_get(void) { return s_rotation; }

void display_rotation_toggle(void)
{
    display_rot_t next = (s_rotation == DISPLAY_ROT_90) ? DISPLAY_ROT_270
                                                        : DISPLAY_ROT_90;
    apply_locked(next);
    save_to_nvs((uint8_t)next);
}
