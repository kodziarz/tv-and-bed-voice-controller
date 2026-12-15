/*
 * sen0539.h - DFRobot SEN0539 (DF2301Q) offline voice recognition, I2C mode.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t sen0539_init(void);

/* False if no read method returned a value written to the module (reads
 * return 0) - commands will then never be seen. */
bool sen0539_reads_ok(void);

/* Latest recognised command ID, 0 if none (reading clears it). */
uint8_t sen0539_get_cmdid(void);

/* False after SEN0539_OFFLINE_AFTER_ERRORS failed reads, until one succeeds. */
bool sen0539_is_online(void);

/* Time (ms since boot) of the last poll; used to detect a stalled poll loop. */
#include <stdint.h>
int64_t sen0539_last_poll_ms(void);

/* Read and discard any pending command ID. */
void sen0539_flush(void);

esp_err_t sen0539_set_wake_time(uint8_t seconds);
esp_err_t sen0539_get_wake_time(uint8_t *seconds);
esp_err_t sen0539_set_mute(bool mute);
/* Module speaker volume, in the module's own levels (see app_config.h). */
esp_err_t sen0539_set_volume(uint8_t level);

/* Volume in % of SEN0539_VOLUME_LEVEL_MIN..MAX; kept for reconnects.
 * Applied at once if the module is online. */
esp_err_t sen0539_set_volume_percent(int percent);

/* Reads a register to verify the I2C link; logs the result. */
esp_err_t sen0539_check(void);

/* Best-effort: end the module's wake window now (see app_config.h). */
void sen0539_force_sleep(void);
