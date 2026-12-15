#pragma once
/*
 * logbuf - keeps the latest console log lines in RAM (ESP_LOGx output).
 * Each line gets a sequence number; a line can be read back until newer
 * lines overwrite it. Settings: app_config.h, section 12.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Call as early as possible in app_main: lines logged before are missed. */
void logbuf_init(void);

/* Sequence number the next line will get (first line = 0). */
uint32_t logbuf_next_seq(void);

/* Copy line `seq` into buf; false if it has been overwritten or not yet written. */
bool logbuf_get(uint32_t seq, char *buf, size_t size);

/* Number of lines the buffer holds. */
int logbuf_capacity(void);
