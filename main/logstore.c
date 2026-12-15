#include "logstore.h"

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>
#include "app_config.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "logbuf.h"
#include "nvs.h"

static const char *TAG = "logstore";

#define NVS_NS "logstore"
#define CLOCK_VALID_AFTER 1700000000   /* 2023-11: earlier = clock not set */

static bool s_mounted;
static uint32_t s_boot;           /* boot counter */
static uint32_t s_batch;          /* next batch number */
static TaskHandle_t s_task;
static volatile bool s_busy;
static volatile logstore_result_t s_result = LOGSTORE_NONE;

/* Request, filled by logstore_save_start() */
static uint32_t s_req_seq;        /* first line logged after the command */
static int64_t s_req_uptime_ms;
static time_t s_req_time;

static uint32_t nvs_counter(nvs_handle_t h, const char *key, bool increment)
{
    uint32_t v = 0;
    nvs_get_u32(h, key, &v);
    if (increment) {
        nvs_set_u32(h, key, v + 1);
        nvs_commit(h);
    }
    return v;
}

static bool clock_valid(time_t t)
{
    return t >= CLOCK_VALID_AFTER;
}

/* Delete the oldest batches until there is room for `need` bytes and fewer
 * than LOG_FLASH_MAX_BATCHES batches. */
static void make_room(size_t need)
{
    for (;;) {
        size_t total = 0, used = 0;
        if (esp_spiffs_info(LOG_PARTITION_LABEL, &total, &used) != ESP_OK) {
            return;
        }
        /* SPIFFS needs free space for its own housekeeping: use 3/4 of it. */
        bool room = used + need <= total / 4 * 3;

        DIR *d = opendir(LOGSTORE_BASE_PATH);
        if (!d) {
            return;
        }
        int count = 0;
        long oldest = -1;
        char oldest_name[260] = "";
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (!strstr(de->d_name, ".log")) {
                continue;
            }
            count++;
            long n = strtol(de->d_name, NULL, 10);
            if (oldest < 0 || n < oldest) {
                oldest = n;
                snprintf(oldest_name, sizeof(oldest_name), "%s", de->d_name);
            }
        }
        closedir(d);

        if ((room && count < LOG_FLASH_MAX_BATCHES) || count == 0) {
            return;
        }
        char path[300];
        snprintf(path, sizeof(path), LOGSTORE_BASE_PATH "/%s", oldest_name);
        ESP_LOGI(TAG, "deleting oldest batch %s (%d batches, %u/%u bytes used)", oldest_name, count,
                 (unsigned)used, (unsigned)total);
        if (unlink(path) != 0) {
            ESP_LOGE(TAG, "cannot delete %s: %s", path, strerror(errno));
            return;
        }
    }
}

static bool write_batch(uint32_t first, uint32_t end, int before, int after)
{
    char name[80];
    if (clock_valid(s_req_time)) {
        struct tm tm;
        localtime_r(&s_req_time, &tm);
        snprintf(name, sizeof(name), "%05lu_%04d%02d%02d-%02d%02d%02d.log", (unsigned long)(s_batch % 100000),
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    } else {
        snprintf(name, sizeof(name), "%05lu_boot%05lu-t%06lu.log", (unsigned long)(s_batch % 100000),
                 (unsigned long)(s_boot % 100000), (unsigned long)(s_req_uptime_ms / 1000 % 1000000));
    }
    char path[300];
    snprintf(path, sizeof(path), LOGSTORE_BASE_PATH "/%s", name);

    make_room((size_t)(end - first) * (LOG_LINE_MAX / 2) + 512);

    FILE *f = fopen(path, "w");
    if (!f) {
        ESP_LOGE(TAG, "cannot create %s: %s", path, strerror(errno));
        return false;
    }
    char date[32] = "unknown (clock not set)";
    if (clock_valid(s_req_time)) {
        struct tm tm;
        localtime_r(&s_req_time, &tm);
        strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &tm);
    }
    fprintf(f, "# tv-and-bed log batch %lu\n", (unsigned long)s_batch);
    fprintf(f, "# saved: %s\n", date);
    fprintf(f, "# boot: %lu, \"save logs\" at uptime %lld.%03lld s\n", (unsigned long)s_boot,
            (long long)(s_req_uptime_ms / 1000), (long long)(s_req_uptime_ms % 1000));
    fprintf(f, "# lines: %d before the command, %d during the next %d ms\n", before, after, LOG_SAVE_AFTER_MS);
    fprintf(f, "# (n) at the start of a line = ms since boot\n");

    char line[LOG_LINE_MAX];
    int lost = 0;
    for (uint32_t seq = first; seq != end; seq++) {
        if (seq == s_req_seq) {
            fprintf(f, "# ---------- \"save logs\" command ----------\n");
        }
        if (logbuf_get(seq, line, sizeof(line))) {
            fprintf(f, "%s\n", line);
        } else {
            lost++;
        }
    }
    if (lost) {
        fprintf(f, "# %d line(s) lost: overwritten before they were saved\n", lost);
    }
    bool ok = !ferror(f);
    if (fclose(f) != 0) {
        ok = false;
    }
    if (!ok) {
        ESP_LOGE(TAG, "writing %s failed (flash full?)", path);
        unlink(path);
        return false;
    }
    size_t total = 0, used = 0;
    esp_spiffs_info(LOG_PARTITION_LABEL, &total, &used);
    ESP_LOGI(TAG, "saved %s: %d lines%s (flash %u/%u bytes used)", path, before + after - lost,
             lost ? " - some lost" : "", (unsigned)used, (unsigned)total);
    return true;
}

static void save_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        vTaskDelay(pdMS_TO_TICKS(LOG_SAVE_AFTER_MS));
        uint32_t end = logbuf_next_seq();
        uint32_t first = s_req_seq >= LOG_RAM_LINES ? s_req_seq - LOG_RAM_LINES : 0;
        int before = (int)(s_req_seq - first);
        int after = (int)(end - s_req_seq);
        if (after > LOG_SAVE_EXTRA_LINES) {
            ESP_LOGW(TAG, "%d lines in %d ms, only the first %d are kept", after, LOG_SAVE_AFTER_MS,
                     LOG_SAVE_EXTRA_LINES);
            after = LOG_SAVE_EXTRA_LINES;
            end = s_req_seq + after;
        }
        ESP_LOGI(TAG, "writing batch %lu: %d + %d lines", (unsigned long)s_batch, before, after);

        bool ok = write_batch(first, end, before, after);
        if (ok) {
            nvs_handle_t h;
            if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
                nvs_set_u32(h, "batch", s_batch + 1);
                nvs_commit(h);
                nvs_close(h);
            }
            s_batch++;
        }
        s_result = ok ? LOGSTORE_SAVED : LOGSTORE_FAILED;
        s_busy = false;
    }
}

bool logstore_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        s_boot = nvs_counter(h, "boot", true);
        s_batch = nvs_counter(h, "batch", false);
        nvs_close(h);
    }

    const esp_vfs_spiffs_conf_t conf = {
        .base_path = LOGSTORE_BASE_PATH,
        .partition_label = LOG_PARTITION_LABEL,
        .max_files = 4,               /* save task + web server */
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cannot mount partition \"%s\": %s - logs cannot be saved (flash the partition table?)",
                 LOG_PARTITION_LABEL, esp_err_to_name(err));
        return false;
    }
    s_mounted = true;

    int count = 0;
    DIR *d = opendir(LOGSTORE_BASE_PATH);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strstr(de->d_name, ".log")) {
                count++;
                long n = strtol(de->d_name, NULL, 10);
                if (n >= 0 && (uint32_t)n >= s_batch) {
                    s_batch = n + 1;      /* NVS lost: continue after the files */
                }
            }
        }
        closedir(d);
    }
    size_t total = 0, used = 0;
    esp_spiffs_info(LOG_PARTITION_LABEL, &total, &used);
    ESP_LOGI(TAG, "boot %lu; %d saved batch(es), %u/%u bytes used; say \"Save logs\" to add one",
             (unsigned long)s_boot, count, (unsigned)used, (unsigned)total);

    xTaskCreate(save_task, "logsave", 6144, NULL, 3, &s_task);
    return s_task != NULL;
}

bool logstore_save_start(void)
{
    if (!s_mounted || !s_task || logbuf_capacity() == 0) {
        ESP_LOGE(TAG, "cannot save logs: %s", !s_mounted ? "log partition not mounted" : "no log buffer");
        return false;
    }
    if (s_busy) {
        ESP_LOGW(TAG, "a save is already running");
        return false;
    }
    s_busy = true;
    s_result = LOGSTORE_NONE;
    s_req_seq = logbuf_next_seq();
    s_req_uptime_ms = esp_timer_get_time() / 1000;
    s_req_time = time(NULL);
    ESP_LOGI(TAG, "SAVE LOGS: latest %d lines + the next %d ms", LOG_RAM_LINES, LOG_SAVE_AFTER_MS);
    xTaskNotifyGive(s_task);
    return true;
}

bool logstore_busy(void)
{
    return s_busy;
}

logstore_result_t logstore_take_result(void)
{
    logstore_result_t r = s_result;
    s_result = LOGSTORE_NONE;
    return r;
}

void logstore_set_time(time_t now)
{
    time_t was = time(NULL);
    struct timeval tv = { .tv_sec = now };
    settimeofday(&tv, NULL);
    if (!clock_valid(was) || was - now > 5 || now - was > 5) {
        ESP_LOGI(TAG, "clock %s - new batches are named by date", clock_valid(was) ? "corrected" : "set");
    }
}

bool logstore_clock_valid(void)
{
    return clock_valid(time(NULL));
}

bool logstore_mounted(void)
{
    return s_mounted;
}
