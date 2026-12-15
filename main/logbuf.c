#include "logbuf.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "app_config.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "logbuf";

#define CAPACITY (LOG_RAM_LINES + LOG_SAVE_EXTRA_LINES)

typedef struct {
    uint32_t seq;
    char text[LOG_LINE_MAX];
} entry_t;

static entry_t *s_ring;
static uint32_t s_next;           /* sequence number of the next line */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_orig;

/* Remove colour escape codes and the trailing newline. */
static void clean(char *s)
{
    char *w = s;
    for (const char *r = s; *r; r++) {
        if (*r == '\033') {
            while (*r && *r != 'm') {
                r++;
            }
            if (!*r) {
                break;
            }
            continue;
        }
        *w++ = *r;
    }
    while (w > s && (w[-1] == '\n' || w[-1] == '\r')) {
        w--;
    }
    *w = '\0';
}

static int hook(const char *fmt, va_list ap)
{
    va_list copy;
    va_copy(copy, ap);
    char line[LOG_LINE_MAX];
    vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);
    clean(line);

    if (line[0] != '\0') {
        portENTER_CRITICAL(&s_lock);
        entry_t *e = &s_ring[s_next % CAPACITY];
        e->seq = s_next++;
        memcpy(e->text, line, sizeof(line));
        portEXIT_CRITICAL(&s_lock);
    }
    return s_orig(fmt, ap);
}

void logbuf_init(void)
{
    s_ring = heap_caps_calloc(CAPACITY, sizeof(entry_t), MALLOC_CAP_8BIT);
    if (!s_ring) {
        ESP_LOGE(TAG, "no memory for %d log lines (%u bytes) - logs cannot be saved", CAPACITY,
                 (unsigned)(CAPACITY * sizeof(entry_t)));
        return;
    }
    for (int i = 0; i < CAPACITY; i++) {
        s_ring[i].seq = UINT32_MAX;
    }
    s_orig = esp_log_set_vprintf(hook);
    ESP_LOGI(TAG, "keeping the latest %d log lines in RAM (+%d while saving, %u bytes)", LOG_RAM_LINES,
             LOG_SAVE_EXTRA_LINES, (unsigned)(CAPACITY * sizeof(entry_t)));
}

uint32_t logbuf_next_seq(void)
{
    portENTER_CRITICAL(&s_lock);
    uint32_t n = s_next;
    portEXIT_CRITICAL(&s_lock);
    return n;
}

bool logbuf_get(uint32_t seq, char *buf, size_t size)
{
    if (!s_ring || size == 0) {
        return false;
    }
    bool ok = false;
    portENTER_CRITICAL(&s_lock);
    const entry_t *e = &s_ring[seq % CAPACITY];
    if (e->seq == seq) {
        size_t n = strnlen(e->text, sizeof(e->text));
        if (n >= size) {
            n = size - 1;
        }
        memcpy(buf, e->text, n);
        buf[n] = '\0';
        ok = true;
    }
    portEXIT_CRITICAL(&s_lock);
    return ok;
}

int logbuf_capacity(void)
{
    return s_ring ? CAPACITY : 0;
}
