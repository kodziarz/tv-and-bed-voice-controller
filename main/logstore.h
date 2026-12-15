#pragma once
/*
 * logstore - saves the RAM log (logbuf) to the "logs" flash partition.
 *
 * One file per save ("batch") in /logs, named
 *     /NNNNN_YYYYMMDD-HHMMSS.log   when the clock is set,
 *     /NNNNN_bootBBBBB-tSSSSSS.log when it is not (boot number, uptime in s).
 * NNNNN increases with every batch (oldest = lowest), so many batches can
 * share one date. The file starts with "#" header lines, then the log lines.
 * Settings: app_config.h, section 12.
 */
#include <stdbool.h>
#include <time.h>

#ifndef LOGSTORE_BASE_PATH
#define LOGSTORE_BASE_PATH "/logs"
#endif

typedef enum {
    LOGSTORE_NONE,        /* nothing finished since the last call */
    LOGSTORE_SAVED,
    LOGSTORE_FAILED,
} logstore_result_t;

/* Mount the partition (formats it if it cannot be mounted). Needs NVS. */
bool logstore_init(void);

/* Start a batch: the lines in RAM now plus those logged during the next
 * LOG_SAVE_AFTER_MS. Returns false (and logs why) if it cannot start. */
bool logstore_save_start(void);

bool logstore_busy(void);

/* Result of the last batch, once; LOGSTORE_NONE while nothing new. */
logstore_result_t logstore_take_result(void);

/* Set the clock (e.g. from a phone over WiFi) so batches get a date. */
void logstore_set_time(time_t now);
bool logstore_clock_valid(void);
bool logstore_mounted(void);
