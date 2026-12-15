/*
 * audio.h - voice prompts played by a DFPlayer Mini (UART control, its own
 * micro-SD card and amplifier, BUSY pin). Playback is blocking.
 *
 * A prompt is a string "NNNN_name": NNNN is the file number on the card
 * (/mp3/NNNN.mp3), the name is only used in the console. See app_config.h.
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

/* Sets up the UART and BUSY pin, resets the player and sets the volume.
 * On failure the system still runs, just without prompts. */
esp_err_t audio_init(void);

/* True once the player has answered on its UART. The answer line
 * (DFPlayer TX) is optional, so false does not mean it cannot play. */
bool audio_player_online(void);

typedef struct {
    bool online;      /* player answered on the UART        */
    int files;        /* files on its card, -1 = unknown     */
    int volume;       /* 0..30 as reported, -1 = unknown     */
} audio_status_t;

/* Queries the player and logs the result; re-applies the volume. */
audio_status_t audio_player_check(void);

/* NULL if BUSY was seen LOW during playback, otherwise the likely cause.
 * Call after at least one prompt was played and while nothing plays. */
const char *audio_busy_problem(void);

/* Prompt volume in % (0..100). Applied at once if the player is set up. */
void audio_set_volume_percent(int percent);

/* Checks silently (volume 0) that the player can start this prompt. */
bool audio_check_prompt(const char *prompt);

/* Plays the prompt to the end. Returns false if it did not start. */
bool audio_play(const char *prompt);
