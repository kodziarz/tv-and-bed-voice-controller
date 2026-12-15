#pragma once
/*
 * Peripheral failures that make a peripheral unusable. Any task reports them
 * with fault_set(); the voice state machine plays the message when no dialog
 * is in progress. Settings: app_config.h, section 11.
 */
#include <stdbool.h>

typedef enum {
    FAULT_VOICE_MODULE,   /* SEN0539 does not answer, or its reads do not work */
    FAULT_IR,             /* LED -> receiver test failed, or sending failed */
    FAULT_BUTTON,         /* stuck pressed */
    FAULT_COUNT,          /* also "none" */
} fault_t;

/* Report the current condition; may be called repeatedly. A failure ends
 * when it has been reported absent for FAULT_CLEAR_MS. */
void fault_set(fault_t f, bool failed, const char *detail);

bool fault_active(fault_t f);

/* Failure whose message should be played now, or FAULT_COUNT. Call it
 * regularly: it also ends repaired failures. */
fault_t fault_next(void);

/* Tell the result of playing fault_prompt(f). */
void fault_spoken(fault_t f, bool played);

const char *fault_prompt(fault_t f);
