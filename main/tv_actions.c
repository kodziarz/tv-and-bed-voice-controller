#include "tv_actions.h"

#include <stdio.h>
#include "app_config.h"
#include "esp_log.h"
#include "fault.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "tv";

typedef enum { ACT_SINGLE, ACT_REPEAT, ACT_CHANNEL } act_type_t;

typedef struct {
    act_type_t type;
    ir_button_t btn;
    int count;
    int delay_ms;
    int channel;
    uint32_t gen;
} tv_action_t;

static QueueHandle_t s_queue;
static volatile uint32_t s_gen;     /* bumped by abort; stale actions stop */

static bool still_valid(const tv_action_t *a)
{
    return a->gen == s_gen;
}

static void send_button(ir_button_t btn)
{
    esp_err_t err = ir_send(btn);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {   /* NOT_FOUND = not learned yet */
        fault_set(FAULT_IR, true, esp_err_to_name(err));
    }
}

static void worker(void *arg)
{
    tv_action_t a;
    for (;;) {
        xQueueReceive(s_queue, &a, portMAX_DELAY);
        if (!still_valid(&a)) {
            continue;
        }
        switch (a.type) {
        case ACT_SINGLE:
            send_button(a.btn);
            break;
        case ACT_REPEAT:
            ESP_LOGI(TAG, "%s x%d", ir_button_name(a.btn), a.count);
            for (int i = 0; i < a.count && still_valid(&a); i++) {
                if (i > 0) {
                    vTaskDelay(pdMS_TO_TICKS(a.delay_ms));
                }
                if (still_valid(&a)) {
                    send_button(a.btn);
                }
            }
            break;
        case ACT_CHANNEL: {
            char digits[8];
            snprintf(digits, sizeof(digits), "%d", a.channel);
            ESP_LOGI(TAG, "channel %s", digits);
            for (const char *p = digits; *p && still_valid(&a); p++) {
                if (p != digits) {
                    vTaskDelay(pdMS_TO_TICKS(CHANNEL_DIGIT_DELAY_MS));
                }
                if (still_valid(&a)) {
                    send_button(IR_BTN_0 + (*p - '0'));
                }
            }
            break;
        }
        }
        if (!still_valid(&a)) {
            ESP_LOGI(TAG, "IR sequence aborted");
        }
    }
}

static bool post(tv_action_t a)
{
    a.gen = s_gen;
    return xQueueSend(s_queue, &a, 0) == pdTRUE;
}

void tv_actions_init(void)
{
    s_queue = xQueueCreate(4, sizeof(tv_action_t));
    xTaskCreate(worker, "tv_actions", 3072, NULL, 5, NULL);
}

bool tv_send_button(ir_button_t btn)
{
    return post((tv_action_t){ .type = ACT_SINGLE, .btn = btn });
}

bool tv_send_repeated(ir_button_t btn, int count, int delay_ms)
{
    return post((tv_action_t){ .type = ACT_REPEAT, .btn = btn, .count = count, .delay_ms = delay_ms });
}

bool tv_send_channel(int channel)
{
    return post((tv_action_t){ .type = ACT_CHANNEL, .channel = channel });
}

bool tv_channel_programmed(int channel)
{
    char digits[8];
    snprintf(digits, sizeof(digits), "%d", channel);
    for (const char *p = digits; *p; p++) {
        if (!ir_is_programmed(IR_BTN_0 + (*p - '0'))) {
            return false;
        }
    }
    return true;
}

void tv_actions_abort(void)
{
    s_gen++;
    xQueueReset(s_queue);
}
