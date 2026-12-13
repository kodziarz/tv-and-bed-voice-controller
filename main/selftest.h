/*
 * selftest.h - peripheral self-test sequence (long button press).
 *
 * 1. speaker chime (clean sine tones)
 * 2. SD card + prompt files, voice module, IR transmitter -> receiver
 *    loopback, stored IR codes, solenoid outputs, button.
 * Every test is announced on the speaker and in the console.
 */
#pragma once

#include <stdbool.h>

/* Returns true if the test should stop (e.g. the button was pressed). */
typedef bool (*selftest_abort_fn)(void);

/* Blocking. Returns the number of failed tests. */
int selftest_run(selftest_abort_fn should_abort);

/* Checks every prompt file referenced in app_config.h (logs each). */
void selftest_check_prompt_files(int *ok, int *total);
