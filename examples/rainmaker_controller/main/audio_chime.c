#include "audio_chime.h"

#include "audio_player.h"
#include "bsp/m5stack_tab5.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "audio_chime";

// To swap the chime, do all three:
//   1. Drop the new file into main/assets/audio/<filename>
//   2. Update EMBED_FILES in main/CMakeLists.txt to match
//   3. Set CHIME_FILE_BASE below to the filename with the dot replaced
//      by an underscore (this is how ESP-IDF derives the asm symbol).
//
//      e.g.  filename "boot_chime.mp3"  →  CHIME_FILE_BASE = boot_chime_mp3
#define CHIME_FILE_BASE startup_sfx_mp3

// Macro plumbing: stringify + concat the base name to derive both the
// `_binary_..._start` / `..._end` asm labels and an array we can take
// addresses of.
#define _CHIME_STR(x)        #x
#define CHIME_STR(x)         _CHIME_STR(x)
#define _CHIME_CAT(a, b, c)  a##b##c
#define CHIME_CAT(a, b, c)   _CHIME_CAT(a, b, c)

extern const uint8_t CHIME_CAT(_binary_, CHIME_FILE_BASE, _start)[]
    asm("_binary_" CHIME_STR(CHIME_FILE_BASE) "_start");
extern const uint8_t CHIME_CAT(_binary_, CHIME_FILE_BASE, _end)[]
    asm("_binary_" CHIME_STR(CHIME_FILE_BASE) "_end");

#define CHIME_DATA_START  CHIME_CAT(_binary_, CHIME_FILE_BASE, _start)
#define CHIME_DATA_END    CHIME_CAT(_binary_, CHIME_FILE_BASE, _end)

#define STARTUP_VOLUME 70   // 0..100; matches UserDemo's default speaker level

static esp_err_t mute_via_codec(AUDIO_PLAYER_MUTE_SETTING setting)
{
    bsp_codec_config_t *codec = bsp_get_codec_handle();
    if (!codec || !codec->set_mute) return ESP_FAIL;
    codec->set_mute(setting == AUDIO_PLAYER_MUTE);
    return ESP_OK;
}

// Tears the player down once the IDLE event lands (the chime has finished
// or playback failed). audio_player_delete() must run off the audio task,
// so we hop onto a tiny FreeRTOS task here.
static void teardown_task(void *arg)
{
    (void)arg;
    audio_player_delete();
    ESP_LOGI(TAG, "player torn down");
    vTaskDelete(NULL);
}

static void on_audio_event(audio_player_cb_ctx_t *ctx)
{
    if (ctx->audio_event == AUDIO_PLAYER_CALLBACK_EVENT_IDLE) {
        // Spawn a one-shot task to tear down — calling audio_player_delete
        // from the player's own callback context deadlocks.
        xTaskCreate(teardown_task, "chime_td", 2048, NULL, 4, NULL);
    }
}

void audio_chime_play_startup(void)
{
    bsp_codec_config_t *codec = bsp_get_codec_handle();
    if (!codec) {
        ESP_LOGE(TAG, "codec handle NULL — bsp_codec_init not called?");
        return;
    }

    if (codec->set_volume) {
        codec->set_volume(STARTUP_VOLUME);
    }
    if (codec->i2s_reconfig_clk_fn) {
        // The startup mp3 is 16-bit, 44.1 kHz, mono. esp-audio-player
        // re-issues this with the actual rate when it parses the header,
        // but seed a sane default so the I2S clock starts up cleanly.
        codec->i2s_reconfig_clk_fn(48000, 16, I2S_SLOT_MODE_STEREO);
    }

    audio_player_config_t cfg = {
        .mute_fn    = mute_via_codec,
        .clk_set_fn = codec->i2s_reconfig_clk_fn,
        .write_fn   = codec->i2s_write,
        .priority   = 5,
        .coreID     = 1,
    };
    if (audio_player_new(cfg) != ESP_OK) {
        ESP_LOGE(TAG, "audio_player_new failed");
        return;
    }
    audio_player_callback_register(on_audio_event, NULL);

    size_t mp3_size = (size_t)(CHIME_DATA_END - CHIME_DATA_START) - 1;
    FILE  *fp       = fmemopen((void *)CHIME_DATA_START, mp3_size, "rb");
    if (!fp) {
        ESP_LOGE(TAG, "fmemopen failed");
        audio_player_delete();
        return;
    }

    if (audio_player_play(fp) != ESP_OK) {
        ESP_LOGE(TAG, "audio_player_play failed");
        fclose(fp);
        audio_player_delete();
        return;
    }
    ESP_LOGI(TAG, "startup chime queued (%u bytes)", (unsigned)mp3_size);
    // fp is closed by the player when playback completes.
}
