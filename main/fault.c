#include "fault.h"

#include <stdint.h>
#include "app_config.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "fault";

static const struct {
    const char *name;
    const char *prompt;
} k_info[FAULT_COUNT] = {
    [FAULT_VOICE_MODULE] = { "voice module", PROMPT_FAIL_VOICE_MODULE },
    [FAULT_IR] = { "infrared", PROMPT_FAIL_INFRARED },
    [FAULT_BUTTON] = { "button", PROMPT_FAIL_BUTTON },
};

static struct {
    bool active;
    bool clearing;          /* reported absent since clear_ms */
    int64_t clear_ms;
    bool pending;           /* message not played yet */
    int64_t due_ms;         /* do not play it earlier */
    int attempts;
    bool ever_spoken;
    int64_t spoken_ms;
} s_f[FAULT_COUNT];
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

void fault_set(fault_t f, bool failed, const char *detail)
{
    bool started = false;
    int64_t now = now_ms();

    portENTER_CRITICAL(&s_lock);
    if (failed) {
        s_f[f].clearing = false;
        if (!s_f[f].active) {
            started = true;
            s_f[f].active = true;
            s_f[f].pending = true;
            s_f[f].attempts = 0;
            s_f[f].due_ms = now;
            if (s_f[f].ever_spoken && s_f[f].spoken_ms + FAULT_MIN_INTERVAL_MS > now) {
                s_f[f].due_ms = s_f[f].spoken_ms + FAULT_MIN_INTERVAL_MS;
            }
        }
    } else if (s_f[f].active && !s_f[f].clearing) {
        s_f[f].clearing = true;
        s_f[f].clear_ms = now;
    }
    portEXIT_CRITICAL(&s_lock);

    if (started) {
        ESP_LOGE(TAG, "PERIPHERAL FAILURE: %s - %s", k_info[f].name, detail ? detail : "");
    }
}

bool fault_active(fault_t f)
{
    return s_f[f].active;
}

fault_t fault_next(void)
{
    fault_t next = FAULT_COUNT;
    int64_t now = now_ms();

    for (fault_t f = 0; f < FAULT_COUNT; f++) {
        bool ended = false;
        portENTER_CRITICAL(&s_lock);
        if (s_f[f].active && s_f[f].clearing && now - s_f[f].clear_ms >= FAULT_CLEAR_MS) {
            s_f[f].active = false;
            s_f[f].clearing = false;
            s_f[f].pending = false;
            ended = true;
        }
        if (next == FAULT_COUNT && s_f[f].pending && !s_f[f].clearing && now >= s_f[f].due_ms) {
            next = f;
        }
        portEXIT_CRITICAL(&s_lock);
        if (ended) {
            ESP_LOGW(TAG, "failure ended: %s works again", k_info[f].name);
        }
    }
#if FAULT_ANNOUNCE_ENABLE
    return next;
#else
    return FAULT_COUNT;
#endif
}

void fault_spoken(fault_t f, bool played)
{
    bool gave_up = false;
    int64_t now = now_ms();

    portENTER_CRITICAL(&s_lock);
    if (played) {
        s_f[f].pending = false;
        s_f[f].ever_spoken = true;
        s_f[f].spoken_ms = now;
    } else if (++s_f[f].attempts >= FAULT_MAX_ATTEMPTS) {
        s_f[f].pending = false;
        gave_up = true;
    } else {
        s_f[f].due_ms = now + FAULT_RETRY_MS;
    }
    portEXIT_CRITICAL(&s_lock);

    if (gave_up) {
        ESP_LOGE(TAG, "message %s could not be played %d times - giving up (file on the SD card? DFPlayer?)",
                 k_info[f].prompt, FAULT_MAX_ATTEMPTS);
    }
}

const char *fault_prompt(fault_t f)
{
    return k_info[f].prompt;
}
