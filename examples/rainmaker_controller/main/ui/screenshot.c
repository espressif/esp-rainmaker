/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "screenshot.h"

#include "lvgl.h"
#include "theme.h"
#include "argtable3/argtable3.h"
#include "bsp/m5stack_tab5.h"
#include "esp_console.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_rmaker_utils.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/soc_caps.h"
#if SOC_JPEG_ENCODE_SUPPORTED
#include "driver/jpeg_encode.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *TAG       = "ui_screenshot";
static const char *MOUNT_PT  = "/sdcard";

#if SOC_JPEG_ENCODE_SUPPORTED
static const char *SCR_EXT = "jpg";
#else
static const char *SCR_EXT = "bmp";
#endif

static bool s_inited = false;

/* On-screen capture-feedback toast. Lives on lv_layer_top so it
 * survives screen changes; auto-dismisses via lv_timer. Single-slot
 * (last call wins) — taking two screenshots in rapid succession just
 * replaces the previous toast. */
static lv_obj_t   *s_toast       = NULL;
static lv_timer_t *s_toast_timer = NULL;
#define SCREENSHOT_TOAST_MS  1500

static void screenshot_toast_dismiss(lv_timer_t *t)
{
    if (s_toast && lv_obj_is_valid(s_toast)) {
        lv_obj_delete_async(s_toast);
    }
    s_toast = NULL;
    if (t) lv_timer_delete(t);
    s_toast_timer = NULL;
}

static void screenshot_show_toast(bool ok, const char *msg)
{
    bsp_display_lock(0);
    /* Replace any in-flight toast — cancel its timer first so it
     * doesn't fire against the new label. */
    if (s_toast_timer) { lv_timer_delete(s_toast_timer); s_toast_timer = NULL; }
    if (s_toast && lv_obj_is_valid(s_toast)) lv_obj_delete(s_toast);
    s_toast = NULL;

    s_toast = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_toast);
    lv_obj_set_size(s_toast, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_toast,
        ok ? UI_COLOR_SURFACE : lv_color_hex(0x4A1F1F), 0);
    lv_obj_set_style_bg_opa(s_toast, LV_OPA_90, 0);
    lv_obj_set_style_radius(s_toast, 16, 0);
    lv_obj_set_style_border_width(s_toast, 1, 0);
    lv_obj_set_style_border_color(s_toast,
        ok ? UI_COLOR_ACCENT : lv_color_hex(0xC53030), 0);
    lv_obj_set_style_pad_hor(s_toast, 24, 0);
    lv_obj_set_style_pad_ver(s_toast, 14, 0);
    lv_obj_align(s_toast, LV_ALIGN_TOP_MID, 0, 80);
    lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lbl = lv_label_create(s_toast);
    lv_label_set_text(lbl, msg);
    lv_obj_set_style_text_color(lbl,
        ok ? UI_COLOR_TEXT : lv_color_hex(0xFF8A8A), 0);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_center(lbl);

    s_toast_timer = lv_timer_create(screenshot_toast_dismiss,
                                    SCREENSHOT_TOAST_MS, NULL);
    if (s_toast_timer) lv_timer_set_repeat_count(s_toast_timer, 1);
    bsp_display_unlock();
}

#if SOC_JPEG_ENCODE_SUPPORTED
/* One engine for all captures: jpeg_new_encoder_engine allocates txlink/rxlink
 * from internal DMA-capable heap; repeated create/destroy next to large PSRAM
 * allocs can fragment and yield ESP_ERR_NO_MEM on a later capture. */
static jpeg_encoder_handle_t s_jpeg_engine;
static bool s_jpeg_engine_ready;

static void screenshot_jpeg_engine_drop(void)
{
    if (s_jpeg_engine_ready && s_jpeg_engine) {
        jpeg_del_encoder_engine(s_jpeg_engine);
        s_jpeg_engine       = NULL;
        s_jpeg_engine_ready = false;
    }
}
#endif

bool ui_screenshot_is_ready(void)
{
    return s_inited;
}

/* ---- Scheduled (delayed) capture --------------------------------------
 * Used to capture screens where the immediate banner-tap trigger is
 * unreachable — e.g. modals on lv_layer_top whose overlay swallows clicks.
 * Tap a delayed-capture button (e.g. Settings → "Capture in 3 s"),
 * navigate to the destination including opening the modal, snapshot
 * fires automatically. */
static lv_timer_t  *s_sched_timer       = NULL;
static lv_obj_t    *s_sched_toast       = NULL;
static lv_obj_t    *s_sched_toast_label = NULL;
static uint32_t     s_sched_deadline_ms = 0;

static void sched_toast_dismiss(void)
{
    if (s_sched_toast && lv_obj_is_valid(s_sched_toast)) {
        /* Synchronous delete (not _async) — sched_tick calls this right
         * before ui_screenshot_capture(), and the top-layer composite
         * pass would otherwise pick up the still-alive toast object. */
        lv_obj_delete(s_sched_toast);
    }
    s_sched_toast       = NULL;
    s_sched_toast_label = NULL;
}

static void sched_cancel(void)
{
    if (s_sched_timer) {
        lv_timer_delete(s_sched_timer);
        s_sched_timer = NULL;
    }
    sched_toast_dismiss();
}

static void sched_show_or_update_toast(uint32_t remaining_ms)
{
    /* Build the countdown text — "Screenshot in 3 s" / "2 s" / "1 s".
     * Sub-second remainder rounds up so the user always sees a
     * non-zero number until the snapshot actually fires. */
    char buf[40];
    uint32_t s = (remaining_ms + 999) / 1000;
    if (s == 0) s = 1;
    snprintf(buf, sizeof(buf), "Screenshot in %u s", (unsigned)s);

    if (!s_sched_toast || !lv_obj_is_valid(s_sched_toast)) {
        s_sched_toast = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(s_sched_toast);
        lv_obj_set_size(s_sched_toast, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(s_sched_toast, UI_COLOR_SURFACE, 0);
        lv_obj_set_style_bg_opa(s_sched_toast, LV_OPA_90, 0);
        lv_obj_set_style_radius(s_sched_toast, 16, 0);
        lv_obj_set_style_border_width(s_sched_toast, 1, 0);
        lv_obj_set_style_border_color(s_sched_toast, UI_COLOR_ACCENT, 0);
        lv_obj_set_style_pad_hor(s_sched_toast, 24, 0);
        lv_obj_set_style_pad_ver(s_sched_toast, 14, 0);
        lv_obj_align(s_sched_toast, LV_ALIGN_TOP_MID, 0, 80);
        lv_obj_remove_flag(s_sched_toast, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(s_sched_toast, LV_OBJ_FLAG_CLICKABLE);

        s_sched_toast_label = lv_label_create(s_sched_toast);
        lv_obj_set_style_text_color(s_sched_toast_label, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(s_sched_toast_label, &lv_font_montserrat_24, 0);
        lv_obj_center(s_sched_toast_label);
    }
    if (s_sched_toast_label && lv_obj_is_valid(s_sched_toast_label)) {
        const char *cur = lv_label_get_text(s_sched_toast_label);
        if (!cur || strcmp(cur, buf) != 0) {
            lv_label_set_text(s_sched_toast_label, buf);
        }
    }
}

static void sched_tick(lv_timer_t *t)
{
    uint32_t now = lv_tick_get();
    int32_t remaining = (int32_t)(s_sched_deadline_ms - now);
    if (remaining <= 0) {
        /* Drop the countdown toast BEFORE firing — otherwise it lands
         * inside the captured frame. The toast is on lv_layer_top so
         * a synchronous delete here removes it from the next render
         * pass, which is exactly when lv_snapshot_take samples. */
        sched_toast_dismiss();
        lv_timer_delete(t);
        s_sched_timer = NULL;
        ui_screenshot_capture();
        return;
    }
    sched_show_or_update_toast((uint32_t)remaining);
}

void ui_screenshot_schedule(uint32_t delay_ms)
{
    if (!s_inited) return;
    if (delay_ms < 500)    delay_ms = 500;
    /* 60 s upper bound covers the longest case we actually need (capture
     * the tap-to-wake hint, which appears ~30 s after the last touch and
     * lingers ~2 s before backlight cut). UI triggers stay well under this;
     * the REPL `screenshot` command is what pushes against the high end. */
    if (delay_ms > 60000)  delay_ms = 60000;

    /* Last-call-wins: cancel any previous schedule so a rapid second
     * tap on the trigger restarts the countdown rather than firing
     * twice. */
    sched_cancel();

    s_sched_deadline_ms = lv_tick_get() + delay_ms;
    sched_show_or_update_toast(delay_ms);
    /* 200 ms tick — fast enough that "1 s" remains briefly visible. */
    s_sched_timer = lv_timer_create(sched_tick, 200, NULL);
}

void ui_screenshot_init(void)
{
    if (s_inited) return;

    ESP_LOGI(TAG, "init: mounting SD card at %s", MOUNT_PT);

    char mount[16];
    strlcpy(mount, MOUNT_PT, sizeof(mount));
    /* Match Tab5 UserDemo headroom — default 4 is tight if anything else
     * touches the SD volume. */
    esp_err_t err = bsp_sdcard_init(mount, 25);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "init: bsp_sdcard_init failed (0x%x); screenshots disabled",
                 (unsigned)err);
        return;
    }
    ESP_LOGI(TAG, "init: SD card mounted at %s", MOUNT_PT);

    /* Verify the filesystem is actually writable by round-tripping a
     * small test file. FAT mount can succeed yet fopen still fail if
     * the card is write-protected or the VFS layer is misconfigured. */
    const char *probe = "/sdcard/_probe.tmp";
    FILE *fp = fopen(probe, "wb");
    if (!fp) {
        ESP_LOGW(TAG, "init: write probe failed — fopen %s errno=%d; "
                 "screenshots disabled", probe, errno);
        return;
    }
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    remove(probe);
    ESP_LOGI(TAG, "init: SD card write-verified OK");

#if SOC_JPEG_ENCODE_SUPPORTED
    /* Grab txlink/rxlink from internal DMA heap before LVGL/tiles fragment it. */
    jpeg_encode_engine_cfg_t encfg = {
        .intr_priority = 0,
        .timeout_ms    = 4000,
    };
    esp_err_t je = jpeg_new_encoder_engine(&encfg, &s_jpeg_engine);
    if (je == ESP_OK) {
        s_jpeg_engine_ready = true;
        ESP_LOGI(TAG, "init: HW JPEG encoder started");
    } else {
        ESP_LOGW(TAG, "init: jpeg_new_encoder_engine failed (%s); retry on 1st capture",
                 esp_err_to_name(je));
    }
#endif

    s_inited = true;
#if SOC_JPEG_ENCODE_SUPPORTED
    ESP_LOGI(TAG, "init: ready, JPEG → %s/scr_*.%s (wall clock or epoch+boot-µs)",
             MOUNT_PT, SCR_EXT);
#else
    ESP_LOGI(TAG, "init: ready, BMP → %s/scr_*.%s", MOUNT_PT, SCR_EXT);
#endif
}

/* Wall-clock stamp when RainMaker time is synced; else Unix epoch seconds from
 * time() (often 0 before SNTP) plus monotonic boot µs from esp_timer so taps
 * do not collide. */
static bool make_filename(char *out, size_t out_len)
{
    uint32_t sub = (uint32_t)(esp_timer_get_time() % 1000000u);

    if (esp_rmaker_time_check()) {
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        int n = snprintf(out, out_len, "%s/scr_%04d%02d%02d_%02d%02d%02d_%06"PRIu32".%s",
                         MOUNT_PT,
                         tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                         tm.tm_hour, tm.tm_min, tm.tm_sec,
                         sub,
                         SCR_EXT);
        if (n > 0 && (size_t)n < out_len) return true;
    }

    int n = snprintf(out, out_len, "%s/scr_%lld_%llu.%s", MOUNT_PT,
                     (long long)time(NULL),
                     (unsigned long long)esp_timer_get_time(),
                     SCR_EXT);
    return (n > 0 && (size_t)n < out_len);
}

#if !SOC_JPEG_ENCODE_SUPPORTED

/* Build a 24-bit uncompressed BMP header for w×h pixels, top-down. */
static void build_bmp_header(uint8_t hdr[54], int w, int h)
{
    uint32_t row_stride = ((uint32_t)w * 3 + 3) & ~3u;
    uint32_t img_size   = row_stride * (uint32_t)h;
    uint32_t file_size  = 54 + img_size;
    int32_t  height     = -h;

    memset(hdr, 0, 54);
    hdr[0] = 'B'; hdr[1] = 'M';
    hdr[2] = file_size      & 0xFF;
    hdr[3] = (file_size>>8) & 0xFF;
    hdr[4] = (file_size>>16)& 0xFF;
    hdr[5] = (file_size>>24)& 0xFF;
    hdr[10] = 54;
    hdr[14] = 40;
    hdr[18] = w        & 0xFF;
    hdr[19] = (w >> 8) & 0xFF;
    hdr[20] = (w >> 16)& 0xFF;
    hdr[21] = (w >> 24)& 0xFF;
    hdr[22] = (uint8_t)(height        & 0xFF);
    hdr[23] = (uint8_t)((height >> 8) & 0xFF);
    hdr[24] = (uint8_t)((height >> 16)& 0xFF);
    hdr[25] = (uint8_t)((height >> 24)& 0xFF);
    hdr[26] = 1;
    hdr[28] = 24;
    hdr[34] = img_size      & 0xFF;
    hdr[35] = (img_size>>8) & 0xFF;
    hdr[36] = (img_size>>16)& 0xFF;
    hdr[37] = (img_size>>24)& 0xFF;
}

#endif /* !SOC_JPEG_ENCODE_SUPPORTED */

static void capture_work(void)
{
    if (!s_inited) {
        ESP_LOGW(TAG, "capture: SD not initialised");
        screenshot_show_toast(false, "No SD card");
        return;
    }

    bsp_display_lock(0);
    lv_obj_t *scr = lv_screen_active();
    if (!scr) {
        ESP_LOGW(TAG, "capture: no active screen");
        bsp_display_unlock();
        return;
    }

    /* If a previous capture's toast is still on screen, drop it before
     * snapshotting — otherwise it would appear inside the captured
     * frame. The new toast fires after the snapshot completes. */
    if (s_toast && lv_obj_is_valid(s_toast)) {
        if (s_toast_timer) {
            lv_timer_delete(s_toast_timer);
            s_toast_timer = NULL;
        }
        lv_obj_delete(s_toast);
        s_toast = NULL;
    }

    int w = lv_obj_get_width(scr);
    int h = lv_obj_get_height(scr);
    uint32_t stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_RGB888);
    uint32_t buf_size = stride * h;

    void *pix_mem = heap_caps_malloc(buf_size, MALLOC_CAP_SPIRAM);
    if (!pix_mem) {
        ESP_LOGE(TAG, "PSRAM alloc failed (%"PRIu32" bytes)", buf_size);
        bsp_display_unlock();
        return;
    }

    lv_draw_buf_t draw_buf;
    lv_draw_buf_init(&draw_buf, w, h, LV_COLOR_FORMAT_RGB888, stride,
                     pix_mem, buf_size);

    lv_result_t res = lv_snapshot_take_to_draw_buf(scr, LV_COLOR_FORMAT_RGB888,
                                                   &draw_buf);
    if (res != LV_RESULT_OK) {
        ESP_LOGE(TAG, "lv_snapshot_take_to_draw_buf failed");
        heap_caps_free(pix_mem);
        bsp_display_unlock();
        return;
    }

    uint8_t *pix = (uint8_t *)draw_buf.data;
    size_t lvgl_stride = draw_buf.header.stride ? draw_buf.header.stride
                                                 : (size_t)w * 3;
    size_t packed_rgb = (size_t)w * (size_t)h * 3;

    /* Composite lv_layer_top() onto the screen capture. Every modal in
     * this app (Style picker, Home/Room picker) is parented to the top
     * layer, which is a sibling of the active screen — not part of its
     * subtree — so `lv_snapshot_take` on the screen above skips it
     * entirely. Snapshot the top layer separately as ARGB8888 and blend
     * it pixel-by-pixel onto the RGB888 screen buffer. */
    {
        uint32_t top_stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_ARGB8888);
        size_t   top_size   = (size_t)top_stride * (size_t)h;
        uint8_t *top_mem    = heap_caps_malloc(top_size, MALLOC_CAP_SPIRAM);
        if (!top_mem) {
            ESP_LOGW(TAG, "top-layer composite skipped: PSRAM alloc failed (%zu bytes)",
                     top_size);
        } else {
            lv_draw_buf_t top_buf;
            lv_draw_buf_init(&top_buf, w, h, LV_COLOR_FORMAT_ARGB8888, top_stride,
                             top_mem, top_size);
            lv_result_t tres = lv_snapshot_take_to_draw_buf(lv_layer_top(),
                                                            LV_COLOR_FORMAT_ARGB8888,
                                                            &top_buf);
            if (tres != LV_RESULT_OK) {
                ESP_LOGW(TAG, "lv_layer_top snapshot failed; modals will be missing");
            } else {
                /* LVGL RGB888/ARGB8888 byte order in memory is B, G, R, (A) —
                 * same byte layout the HW JPEG encoder consumes for RGB888,
                 * so the indices match between source and destination. */
                size_t blended = 0;
                for (int y = 0; y < h; y++) {
                    const uint8_t *srow = top_mem + (size_t)y * top_stride;
                    uint8_t       *drow = pix     + (size_t)y * lvgl_stride;
                    for (int x = 0; x < w; x++) {
                        uint8_t a = srow[x * 4 + 3];
                        if (a == 0) continue;
                        uint8_t b = srow[x * 4 + 0];
                        uint8_t g = srow[x * 4 + 1];
                        uint8_t r = srow[x * 4 + 2];
                        uint8_t *dpx = drow + x * 3;
                        if (a == 255) {
                            dpx[0] = b; dpx[1] = g; dpx[2] = r;
                        } else {
                            uint16_t ia = 255 - a;
                            dpx[0] = (uint8_t)((b * a + dpx[0] * ia + 127) / 255);
                            dpx[1] = (uint8_t)((g * a + dpx[1] * ia + 127) / 255);
                            dpx[2] = (uint8_t)((r * a + dpx[2] * ia + 127) / 255);
                        }
                        blended++;
                    }
                }
                if (blended) {
                    ESP_LOGI(TAG, "composited top layer (%zu px) into screenshot",
                             blended);
                }
            }
            heap_caps_free(top_mem);
        }
    }
    bsp_display_unlock();

#if SOC_JPEG_ENCODE_SUPPORTED
    /* JPEG output is much smaller than raw RGB; leave margin for FAT. */
    uint64_t need_bytes = (uint64_t)(packed_rgb / 8) + (1 * 1024 * 1024);
#else
    uint32_t row_stride = ((uint32_t)w * 3 + 3) & ~3u;
    uint64_t need_bytes = 54 + (uint64_t)row_stride * (uint64_t)h;
#endif

    uint64_t total = 0;
    uint64_t free_bytes = 0;
    if (esp_vfs_fat_info(MOUNT_PT, &total, &free_bytes) == ESP_OK) {
        ESP_LOGI(TAG, "SD free: %"PRIu64" / %"PRIu64" bytes (need ~%"PRIu64")",
                 free_bytes, total, need_bytes);
        if (free_bytes < need_bytes + (512 * 1024)) {
            ESP_LOGE(TAG, "not enough free space for capture");
            heap_caps_free(pix_mem);
            screenshot_show_toast(false, "SD card full");
            return;
        }
    } else {
        ESP_LOGW(TAG, "esp_vfs_fat_info failed; continuing anyway");
    }

    char path[96];
    if (!make_filename(path, sizeof(path))) {
        ESP_LOGE(TAG, "make_filename failed");
        heap_caps_free(pix_mem);
        return;
    }

#if SOC_JPEG_ENCODE_SUPPORTED
    uint8_t *enc_in = (uint8_t *)pix;
    uint32_t enc_in_size = (uint32_t)(lvgl_stride * (size_t)h);
    uint8_t *packed = NULL;
    size_t packed_alloc_sz = 0;

    if (lvgl_stride != (size_t)w * 3) {
        jpeg_encode_memory_alloc_cfg_t in_mem_cfg = {
            .buffer_direction = JPEG_ENC_ALLOC_INPUT_BUFFER,
        };
        packed = (uint8_t *)jpeg_alloc_encoder_mem(packed_rgb, &in_mem_cfg,
                                                   &packed_alloc_sz);
        if (!packed) {
            ESP_LOGE(TAG, "jpeg_alloc_encoder_mem (packed RGB) failed");
            heap_caps_free(pix_mem);
            return;
        }
        for (int y = 0; y < h; y++) {
            memcpy(packed + (size_t)y * (size_t)w * 3,
                   pix + (size_t)y * lvgl_stride,
                   (size_t)w * 3);
        }
        enc_in = packed;
        enc_in_size = (uint32_t)packed_rgb;
    }

    /* Worst-case compressed size grows with scene detail; margin uses packed_rgb/4. */
    size_t jpg_cap = packed_rgb / 4;
    if (jpg_cap < 768 * 1024) {
        jpg_cap = 768 * 1024;
    }

    jpeg_encode_memory_alloc_cfg_t out_mem_cfg = {
        .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER,
    };
    size_t jpg_buf_alloc = 0;
    uint8_t *jpg_buf = (uint8_t *)jpeg_alloc_encoder_mem(jpg_cap, &out_mem_cfg,
                                                         &jpg_buf_alloc);
    if (!jpg_buf) {
        ESP_LOGE(TAG, "jpeg_alloc_encoder_mem (JPEG out) failed");
        if (packed) {
            free(packed);
        }
        heap_caps_free(pix_mem);
        return;
    }

    jpeg_encode_engine_cfg_t encode_eng_cfg = {
        .intr_priority = 0,
        .timeout_ms = 4000,
    };

    esp_err_t jerr = ESP_OK;
    if (!s_jpeg_engine_ready) {
        jerr = jpeg_new_encoder_engine(&encode_eng_cfg, &s_jpeg_engine);
        if (jerr != ESP_OK) {
            ESP_LOGE(TAG, "jpeg_new_encoder_engine failed (%s)",
                     esp_err_to_name(jerr));
            free(jpg_buf);
            if (packed) {
                free(packed);
            }
            heap_caps_free(pix_mem);
            return;
        }
        s_jpeg_engine_ready = true;
    }

    jpeg_encode_cfg_t enc_cfg = {
        .height = (uint32_t)h,
        .width = (uint32_t)w,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB888,
        .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
        .image_quality = 85,
    };

    uint32_t jpg_size = 0;
    jerr = jpeg_encoder_process(s_jpeg_engine, &enc_cfg, enc_in, enc_in_size,
                                jpg_buf, (uint32_t)jpg_buf_alloc, &jpg_size);

    if (packed) {
        free(packed);
        packed = NULL;
    }

    if (jerr != ESP_OK) {
        ESP_LOGE(TAG, "jpeg_encoder_process failed (%s)", esp_err_to_name(jerr));
        screenshot_jpeg_engine_drop();
        free(jpg_buf);
        heap_caps_free(pix_mem);
        return;
    }

    if (jpg_size < 4 || jpg_size > (uint32_t)jpg_buf_alloc) {
        ESP_LOGE(TAG, "jpeg out size bad (%"PRIu32" vs alloc %zu)", jpg_size,
                 jpg_buf_alloc);
        free(jpg_buf);
        heap_caps_free(pix_mem);
        return;
    }
    if (jpg_buf[0] != 0xFF || jpg_buf[1] != 0xD8) {
        ESP_LOGE(TAG, "jpeg output missing SOI");
        free(jpg_buf);
        heap_caps_free(pix_mem);
        return;
    }

    /* The encoder driver synchronises caches internally on completion.
     * A previous explicit M2C msync here corrupted the leading ~640 bytes
     * of the output (first non-zero byte at offset 640 in every capture)
     * because the DMA write hadn't fully settled to DRAM by the time the
     * manual msync forced the CPU to re-fetch — and the manual sync
     * doesn't replicate the encoder driver's completion handshake. */

    /* Unbuffered I/O to the final path (no stdio FILE buffer, no f_rename).
     * f_rename from a temp returned ENOENT here (FatFs did not resolve the old path);
     * writing the real name directly avoids that and still skips stdio. */
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        ESP_LOGE(TAG, "open %s failed (errno=%d)", path, errno);
        free(jpg_buf);
        heap_caps_free(pix_mem);
        return;
    }

    ssize_t nw = write(fd, jpg_buf, (size_t)jpg_size);
    bool write_ok = (nw == (ssize_t)jpg_size);
    if (!write_ok) {
        ESP_LOGE(TAG, "write %s failed (%zd/%"PRIu32", errno=%d)", path, nw, jpg_size,
                 errno);
    }

    if (write_ok && fsync(fd) != 0) {
        ESP_LOGE(TAG, "fsync %s failed (errno=%d)", path, errno);
        write_ok = false;
    }

    /* Re-opening by path after close sometimes returned ENOENT while the file
     * on SD was fine — FatFs/VFS path lookup vs the open FIL.
     * fstat on this fd uses f_size(FIL) and matches what we wrote. */
    bool verified = false;
    struct stat st;
    if (write_ok) {
        if (fstat(fd, &st) != 0) {
            ESP_LOGW(TAG, "fstat %s before close failed (errno=%d)", path, errno);
        } else if ((off_t)jpg_size != st.st_size) {
            ESP_LOGW(TAG, "fstat size mismatch %s (%ld vs %"PRIu32")", path,
                     (long)st.st_size, jpg_size);
        } else {
            verified = true;
        }
    }

    if (close(fd) != 0) {
        ESP_LOGE(TAG, "close %s failed (errno=%d)", path, errno);
        write_ok = false;
        verified = false;
    }

    free(jpg_buf);

    if (write_ok && verified) {
        ESP_LOGI(TAG, "captured %d×%d → %s (%"PRIu32" bytes JPEG)", w, h, path,
                 jpg_size);
        /* Toast only shows the filename component to keep it short.
         * strrchr is safe — path always contains "/sdcard/scr_..." */
        /* Sized for path[96] + "Saved " prefix + NUL. */
        char toast[128];
        const char *slash = strrchr(path, '/');
        snprintf(toast, sizeof(toast), "Saved %s",
                 slash ? slash + 1 : path);
        screenshot_show_toast(true, toast);
    } else if (write_ok) {
        ESP_LOGW(TAG, "wrote %s but pre-close size verify failed", path);
        screenshot_show_toast(false, "Saved but verify failed");
    } else {
        (void)remove(path);
        screenshot_show_toast(false, "Screenshot failed");
    }

#else /* BMP fallback */

    uint32_t row_stride_bmp = ((uint32_t)w * 3 + 3) & ~3u;
    uint8_t  pad_bytes[3] = { 0, 0, 0 };
    uint32_t pad = row_stride_bmp - (uint32_t)w * 3;

    FILE *f = fopen(path, "wb");
    if (!f) {
        ESP_LOGE(TAG, "fopen %s failed (errno=%d)", path, errno);
        heap_caps_free(pix_mem);
        return;
    }

    uint8_t hdr[54];
    build_bmp_header(hdr, w, h);
    bool write_ok = true;
    size_t total_written = 0;
    size_t n;

    n = fwrite(hdr, 1, sizeof(hdr), f);
    total_written += n;
    if (n != sizeof(hdr)) {
        ESP_LOGE(TAG, "hdr fwrite failed (%zu/%zu, errno=%d)", n, sizeof(hdr), errno);
        write_ok = false;
    }

    if (write_ok) {
        size_t row_bytes = (size_t)w * 3;
        for (int y = 0; y < h; y++) {
            n = fwrite(pix + (size_t)y * lvgl_stride, 1, row_bytes, f);
            total_written += n;
            if (n != row_bytes) {
                ESP_LOGE(TAG, "row %d fwrite failed (%zu/%zu, errno=%d)",
                         y, n, row_bytes, errno);
                write_ok = false;
                break;
            }
            if (pad) {
                n = fwrite(pad_bytes, 1, pad, f);
                total_written += n;
                if (n != pad) {
                    ESP_LOGE(TAG, "row %d pad fwrite failed (%zu/%"PRIu32", errno=%d)",
                             y, n, pad, errno);
                    write_ok = false;
                    break;
                }
            }
        }
    }

    int rc;
    rc = fflush(f);
    if (rc != 0) {
        ESP_LOGE(TAG, "fflush failed (errno=%d)", errno);
        write_ok = false;
    }
    rc = fsync(fileno(f));
    if (rc != 0) {
        ESP_LOGE(TAG, "fsync failed (errno=%d)", errno);
        write_ok = false;
    }
    rc = fclose(f);
    if (rc != 0) {
        ESP_LOGE(TAG, "fclose failed (errno=%d)", errno);
        write_ok = false;
    }

    if (write_ok) {
        struct stat st;
        if (stat(path, &st) == 0) {
            ESP_LOGI(TAG, "captured %d×%d → %s (%ld bytes)", w, h, path,
                     (long)st.st_size);
        } else {
            ESP_LOGW(TAG, "captured %d×%d → %s (%zu written) but stat "
                     "failed (errno=%d)", w, h, path, total_written, errno);
        }
        /* Sized for path[96] + "Saved " prefix + NUL. */
        char toast[128];
        const char *slash = strrchr(path, '/');
        snprintf(toast, sizeof(toast), "Saved %s",
                 slash ? slash + 1 : path);
        screenshot_show_toast(true, toast);
    } else {
        ESP_LOGE(TAG, "write failed after %zu bytes; removing %s", total_written, path);
        remove(path);
        screenshot_show_toast(false, "Screenshot failed");
    }

#endif /* SOC_JPEG_ENCODE_SUPPORTED */

    heap_caps_free(pix_mem);
}

static TaskHandle_t s_capture_task;

static void capture_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        capture_work();
    }
}

static void ensure_capture_task(void)
{
    if (s_capture_task) {
        return;
    }
    /* Internal stack. The pixel buffer and JPEG output are in PSRAM;
     * this task must not call into a cache-suspended flash section. */
    if (xTaskCreate(capture_task, "scr_shot", 10240, NULL, 3, &s_capture_task) != pdPASS) {
        s_capture_task = NULL;
    }
}

void ui_screenshot_capture(void)
{
    ensure_capture_task();
    if (s_capture_task && xTaskGetCurrentTaskHandle() != s_capture_task) {
        xTaskNotifyGive(s_capture_task);
        return;
    }
    capture_work();
}

/* ---- REPL `screenshot` command ----------------------------------------
 * Triggers a capture from the UART console — independent of the touch
 * surface. Two screens are impossible to capture via banner-tap or
 * banner-long-press: the home/room picker (asynchronous cloud loads can
 * exceed any reasonable delay typed on a UI control) and the tap-to-wake
 * hint (touch wakes the screen, defeating the trigger). The REPL has no
 * such coupling.
 *
 * The console task is not the LVGL task, so we must hop the scheduling
 * call onto it via lv_async_call under the bsp_display_lock — same
 * pattern as the rmaker_data → UI marshaller in app_main.c. */
static struct {
    struct arg_int *delay_ms;
    struct arg_end *end;
} s_scr_args;

static void screenshot_immediate_run(void *unused)
{
    (void)unused;
    ui_screenshot_capture();
}

static void screenshot_scheduled_run(void *param)
{
    ui_screenshot_schedule((uint32_t)(uintptr_t)param);
}

static int screenshot_cmd_handler(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&s_scr_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, s_scr_args.end, argv[0]);
        return 1;
    }
    if (!s_inited) {
        printf("Screenshot disabled (no SD card)\n");
        return 1;
    }

    /* No delay → bypass the countdown path entirely. The countdown
     * exists so the operator can navigate to a different screen after
     * triggering; the bare `screenshot` command is for "capture what's
     * on screen right now", which doesn't need (and shouldn't show)
     * the toast. */
    if (s_scr_args.delay_ms->count == 0 || s_scr_args.delay_ms->ival[0] <= 0) {
        bsp_display_lock(0);
        lv_async_call(screenshot_immediate_run, NULL);
        bsp_display_unlock();
        printf("Screenshot triggered\n");
        return 0;
    }

    uint32_t delay = (uint32_t)s_scr_args.delay_ms->ival[0];
    bsp_display_lock(0);
    lv_async_call(screenshot_scheduled_run, (void *)(uintptr_t)delay);
    bsp_display_unlock();
    printf("Screenshot scheduled in %u ms\n", (unsigned)delay);
    return 0;
}

esp_err_t ui_screenshot_register_console_commands(void)
{
    s_scr_args.delay_ms = arg_int0(NULL, NULL, "<delay_ms>",
                                   "delay before capture, ms (default 1000, max 60000)");
    s_scr_args.end = arg_end(2);

    const esp_console_cmd_t cmd = {
        .command  = "screenshot",
        .help     = "Capture a screenshot to /sdcard after an optional delay",
        .hint     = NULL,
        .func     = &screenshot_cmd_handler,
        .argtable = &s_scr_args,
    };
    return esp_console_cmd_register(&cmd);
}
