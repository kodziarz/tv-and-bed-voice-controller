#include "button.h"

#include <stdbool.h>
#include "app_config.h"
#include "bed.h"
#include "esp_log.h"
#include "fault.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tv_actions.h"

static const char *TAG = "button";
static button_cb_t s_cb;
static volatile bool s_armed;     /* false until the button is seen released */

#define POLL_MS 10

static void button_task(void *arg)
{
    bool stable_pressed = false;
    bool raw_last = false;
    int raw_stable_ms = 0;
    int held_ms = 0;
    bool long_sent = false;
    int low_ms = 0;               /* counted even while not armed */

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
        bool raw = gpio_get_level(PIN_BUTTON) == 0;
        if (raw != raw_last) {
            raw_last = raw;
            raw_stable_ms = 0;
        } else if (raw_stable_ms < BUTTON_DEBOUNCE_MS) {
            raw_stable_ms += POLL_MS;
        }

        if (!raw) {
            if (low_ms >= BUTTON_STUCK_MS) {
                fault_set(FAULT_BUTTON, false, "released");
            }
            low_ms = 0;
        } else if (low_ms < BUTTON_STUCK_MS) {
            low_ms += POLL_MS;
            if (low_ms >= BUTTON_STUCK_MS) {
                fault_set(FAULT_BUTTON, true, "pressed without a break - stuck, or GPIO shorted to GND");
            }
        }

        if (!s_armed) {
            if (!raw && raw_stable_ms >= BUTTON_DEBOUNCE_MS) {
                s_armed = true;
                ESP_LOGW(TAG, "button released - now active");
            }
            continue;
        }

        if (raw_stable_ms >= BUTTON_DEBOUNCE_MS && raw != stable_pressed) {
            stable_pressed = raw;
            if (stable_pressed) {
                ESP_LOGI(TAG, "pressed - stopping all outputs");
                bed_stop_all();
                tv_actions_abort();
                held_ms = 0;
                long_sent = false;
            } else if (!long_sent) {
                ESP_LOGI(TAG, "short press (%d ms)", held_ms);
                s_cb(BUTTON_SHORT);
            } else {
                ESP_LOGI(TAG, "released after long press");
            }
        }

        if (stable_pressed && !long_sent) {
            held_ms += POLL_MS;
            if (held_ms >= BUTTON_LONG_PRESS_MS) {
                long_sent = true;
                ESP_LOGI(TAG, "long press (%d ms)", held_ms);
                s_cb(BUTTON_LONG);
            }
        }
    }
}

bool button_init(button_cb_t cb)
{
    s_cb = cb;
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << PIN_BUTTON,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&cfg);
    vTaskDelay(pdMS_TO_TICKS(5));

    int low = 0;
    for (int i = 0; i < 10; i++) {
        low += gpio_get_level(PIN_BUTTON) == 0;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    s_armed = (low == 0);
    if (!s_armed) {
        ESP_LOGW(TAG, "button on GPIO%d reads PRESSED at boot - held, or shorted to GND? "
                 "Ignored until released.", PIN_BUTTON);
    } else {
        ESP_LOGI(TAG, "button on GPIO%d idle (released)", PIN_BUTTON);
    }
    xTaskCreate(button_task, "button", 3072, NULL, 6, NULL);
    return s_armed;
}
