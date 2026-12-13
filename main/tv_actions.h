/*
 * tv_actions.h - IR sequences (single press, repeated press, channel number)
 * executed in a background task so the voice dialog stays responsive.
 */
#pragma once

#include <stdbool.h>
#include "ir.h"

void tv_actions_init(void);
bool tv_send_button(ir_button_t btn);
bool tv_send_repeated(ir_button_t btn, int count, int delay_ms);
bool tv_send_channel(int channel);
/* True if every digit button needed for this channel is programmed. */
bool tv_channel_programmed(int channel);
/* Drop queued sequences and stop the running one after its current press. */
void tv_actions_abort(void);
