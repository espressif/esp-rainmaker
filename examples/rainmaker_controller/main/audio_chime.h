#pragma once

// One-shot startup chime using esp-audio-player + the m5stack_tab5 BSP
// codec. Plays the embedded startup_sfx.mp3 once, then tears the player
// down on AUDIO_EVENT_IDLE so the codec stays free for future use.
//
// Call from app_main AFTER bsp_codec_init() has run.
void audio_chime_play_startup(void);
