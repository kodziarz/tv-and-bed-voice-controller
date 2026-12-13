/*
 * audio.h - voice prompts: 16-bit PCM WAV files from the micro-SD card,
 * played through the MAX98357A (I2S). Playback is blocking.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

/* Mounts the SD card and sets up I2S. On SD failure the system still runs,
 * just without prompts. */
esp_err_t audio_init(void);

bool audio_sd_ok(void);

/* Checks that the prompt exists and is a playable WAV; logs the result. */
bool audio_check_prompt(const char *path);

typedef struct {
    int freq_hz;      /* 0 = pause */
    int ms;
} audio_tone_t;

/* Clean sine tones with fade in/out; level_pct = peak level in % of full
 * scale (further scaled by AUDIO_VOLUME_PERCENT). Blocking. */
void audio_play_tones(const audio_tone_t *tones, size_t count, int level_pct);

/* Single short sine beep. */
void audio_beep(int freq_hz, int ms);

/* Verifies the SD card answers; re-mounts it if it was removed / not
 * mounted at boot. */
bool audio_sd_check(void);

/* Plays the file to the end. Returns false if it could not be played. */
bool audio_play(const char *path);
