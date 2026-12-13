/*
 * button.h - push button on GPIO17 (to GND, internal pull-up).
 * Press: immediately stops solenoids and IR sequences.
 * Release before BUTTON_LONG_PRESS_MS: BUTTON_SHORT event.
 * Held for BUTTON_LONG_PRESS_MS: BUTTON_LONG event (starts the self-test).
 */
#pragma once

#include <stdbool.h>

typedef enum { BUTTON_SHORT, BUTTON_LONG } button_event_t;
typedef void (*button_cb_t)(button_event_t ev);

/* Returns false if the button reads pressed at boot (stuck / shorted);
 * it is then ignored until released. */
bool button_init(button_cb_t cb);
