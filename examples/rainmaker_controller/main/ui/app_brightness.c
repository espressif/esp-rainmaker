#include "app_brightness.h"

#include "bsp/m5stack_tab5.h"
#include "esp_log.h"
#include "nvs.h"

static const char *TAG           = "ui_brightness";
static const char *NVS_NAMESPACE = "ui";
static const char *NVS_KEY       = "brightness";

#define BRIGHTNESS_MIN 1
#define BRIGHTNESS_MAX 100

static int s_brightness = 100;
static int s_stored = -1;

// Squared-curve (γ≈2). The BSP applies a linear PWM mapping, so without
// this the bottom half of the slider would barely change visible
// luminance. Min PWM clamped to 1 so the dimmest setting stays visible.
static int perceptual_to_pwm(int pct)
{
    if (pct <= 0)   return 0;
    if (pct >= 100) return 100;
    int v = (pct * pct) / 100;
    return v < 1 ? 1 : v;
}

static void apply(int pct)
{
    if (pct < BRIGHTNESS_MIN) pct = BRIGHTNESS_MIN;
    if (pct > BRIGHTNESS_MAX) pct = BRIGHTNESS_MAX;
    s_brightness = pct;
    bsp_display_brightness_set(perceptual_to_pwm(pct));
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

void app_brightness_init(void)
{
    uint8_t v = 100;
    if (load_from_nvs(&v) == ESP_OK && v >= BRIGHTNESS_MIN && v <= BRIGHTNESS_MAX) {
        apply((int)v);
    } else {
        apply(100);
    }
    s_stored = s_brightness;
    ESP_LOGI(TAG, "init: %d%%", s_brightness);
}

int app_brightness_get(void) { return s_brightness; }

void app_brightness_set(int pct)
{
    apply(pct);
}

void app_brightness_store(void)
{
    if (s_brightness == s_stored) {
        return;
    }
    save_to_nvs((uint8_t)s_brightness);
    s_stored = s_brightness;
}
