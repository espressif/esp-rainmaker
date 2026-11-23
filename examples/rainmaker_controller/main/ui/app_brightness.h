#pragma once

// Persistent display brightness (1..100). Applies a γ≈2 perceptual curve
// internally so the user-facing percentage tracks perceived luminance
// rather than raw PWM duty (which is what bsp_display_brightness_set
// expects). Persisted to NVS so the user's setting survives reboot.
//
// Call app_brightness_init() once early in app_main, after
// bsp_display_backlight_on(). The initial flash to 100 % from
// bsp_display_backlight_on is briefly overridden by the saved value.

void app_brightness_init(void);
int  app_brightness_get(void);
void app_brightness_set(int pct);
/* Write the current value to NVS. No-op when it matches the stored value.
 * The slider calls this when the drag ends, not on every step. */
void app_brightness_store(void);
