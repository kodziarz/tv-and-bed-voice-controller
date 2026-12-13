/*
 * voice_sm.h - voice control state machine (state-machine.txt).
 */
#pragma once

#include "button.h"

/* Starts the state-machine task. */
void voice_sm_start(void);

/* Push-button events (pass to button_init). */
void voice_sm_button_event(button_event_t ev);
