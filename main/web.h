#pragma once
/*
 * web - WiFi access point + small web server (app_config.h, section 13):
 *   /            saved log batches (links) and a live console
 *   /batch?f=N   one saved batch
 *   /raw?f=N     the same as a text file (download)
 *   /live?from=S log lines from RAM with sequence number >= S
 *   /time?t=..   the browser sets the clock (batches get a date)
 * The live console is read from RAM only; nothing is written to flash.
 */
#include <stdbool.h>

bool web_start(void);
