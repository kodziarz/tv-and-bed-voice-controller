/*
 * selftest.h - peripheral self-test sequence (long button press).
 *
 * 1. speaker chime
 * 2. DFPlayer (UART, SD card, prompt files), voice module, IR transmitter -> receiver
 *    loopback, stored IR codes, solenoid outputs, button.
 * Every test is announced on the speaker and in the console.
 */
#pragma once

#include <stdbool.h>

/* Returns true if the test should stop (e.g. the button was pressed). */
typedef bool (*selftest_abort_fn)(void);

/* Blocking. Returns the number of failed tests. */
int selftest_run(selftest_abort_fn should_abort);

/* Number of prompt files referenced in app_config.h. */
int selftest_prompt_count(void);
