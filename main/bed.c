#include "bed.h"

#include <stdbool.h>
#include "app_config.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "bed";

#define CH_COUNT        4
#define PWM_RES         LEDC_TIMER_10_BIT
#define DUTY_FULL       (1 << 10)            /* LEDC: 2^res = 100 % */
#define DUTY_HOLD       (DUTY_FULL * BED_HOLD_DUTY_PERCENT / 100)

/* index = axis * 2 + dir */
static const gpio_num_t k_pins[CH_COUNT] = { PIN_BED_UP, PIN_BED_DOWN, PIN_BACK_UP, PIN_BACK_DOWN };
static const char *const k_names[CH_COUNT] = { "bed up", "bed down", "back up", "back down" };

static SemaphoreHandle_t s_mutex;
static esp_timer_handle_t s_stop_timer[CH_COUNT];
static esp_timer_handle_t s_hold_timer[CH_COUNT];
static bool s_active[CH_COUNT];

static void set_duty(int ch, uint32_t duty)
{
    ledc_set_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch);
}

/* call with mutex held; returns true if the channel was running */
static bool stop_locked(int ch)
{
    esp_timer_stop(s_stop_timer[ch]);
    esp_timer_stop(s_hold_timer[ch]);
    set_duty(ch, 0);
    bool was = s_active[ch];
    if (was) {
        ESP_LOGI(TAG, "%s stopped", k_names[ch]);
    }
    s_active[ch] = false;
    return was;
}

static void stop_timer_cb(void *arg)
{
    int ch = (int)(intptr_t)arg;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    stop_locked(ch);
    xSemaphoreGive(s_mutex);
}

static void hold_timer_cb(void *arg)
{
    int ch = (int)(intptr_t)arg;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_active[ch]) {
        set_duty(ch, DUTY_HOLD);
    }
    xSemaphoreGive(s_mutex);
}

void bed_outputs_safe(void)
{
    for (int ch = 0; ch < CH_COUNT; ch++) {
        gpio_reset_pin(k_pins[ch]);
        gpio_set_direction(k_pins[ch], GPIO_MODE_OUTPUT);
        gpio_set_level(k_pins[ch], 0);
    }
}

void bed_init(void)
{
    s_mutex = xSemaphoreCreateMutex();

    ledc_timer_config_t tcfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = PWM_RES,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = BED_PWM_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&tcfg));

    for (int ch = 0; ch < CH_COUNT; ch++) {
        ledc_channel_config_t ccfg = {
            .gpio_num = k_pins[ch],
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel = (ledc_channel_t)ch,
            .timer_sel = LEDC_TIMER_0,
            .duty = 0,
            .hpoint = 0,
        };
        ESP_ERROR_CHECK(ledc_channel_config(&ccfg));

        esp_timer_create_args_t a = { .callback = stop_timer_cb, .arg = (void *)(intptr_t)ch, .name = "bed_stop" };
        ESP_ERROR_CHECK(esp_timer_create(&a, &s_stop_timer[ch]));
        a.callback = hold_timer_cb;
        a.name = "bed_hold";
        ESP_ERROR_CHECK(esp_timer_create(&a, &s_hold_timer[ch]));
    }
    ESP_LOGI(TAG, "outputs ready (all OFF): bed up GPIO%d, bed down GPIO%d, back up GPIO%d, back down GPIO%d; "
             "hold duty %d%%", PIN_BED_UP, PIN_BED_DOWN, PIN_BACK_UP, PIN_BACK_DOWN, BED_HOLD_DUTY_PERCENT);
}

int bed_active_mask(void)
{
    int m = 0;
    for (int ch = 0; ch < CH_COUNT; ch++) {
        m |= s_active[ch] << ch;
    }
    return m;
}

void bed_move(bed_axis_t axis, bed_dir_t dir, uint32_t seconds)
{
    bed_move_ms(axis, dir, seconds * 1000);
}

const char *bed_output_name(bed_axis_t axis, bed_dir_t dir)
{
    return k_names[axis * 2 + dir];
}

void bed_move_ms(bed_axis_t axis, bed_dir_t dir, uint32_t ms)
{
    int ch = axis * 2 + dir;
    int opposite = axis * 2 + (1 - dir);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool need_dead_time = stop_locked(opposite);
#if !BED_ALLOW_SIMULTANEOUS_AXES
    int other = (1 - axis) * 2;
    need_dead_time |= stop_locked(other);
    need_dead_time |= stop_locked(other + 1);
#endif
    if (need_dead_time) {
        ESP_LOGI(TAG, "direction change: waiting %d ms dead time", BED_DIRECTION_DEAD_TIME_MS);
        xSemaphoreGive(s_mutex);
        vTaskDelay(pdMS_TO_TICKS(BED_DIRECTION_DEAD_TIME_MS));
        xSemaphoreTake(s_mutex, portMAX_DELAY);
    }

    /* (Re)start this channel for the requested time. */
    esp_timer_stop(s_stop_timer[ch]);
    esp_timer_stop(s_hold_timer[ch]);
    set_duty(ch, DUTY_FULL);
    s_active[ch] = true;
    esp_timer_start_once(s_stop_timer[ch], (uint64_t)ms * 1000ULL);
    if (BED_HOLD_DUTY_PERCENT < 100 && ms > BED_PULL_IN_MS) {
        esp_timer_start_once(s_hold_timer[ch], (uint64_t)BED_PULL_IN_MS * 1000ULL);
    }
    ESP_LOGI(TAG, "%s ON for %.1f s (GPIO%d)", k_names[ch], ms / 1000.0, k_pins[ch]);
    xSemaphoreGive(s_mutex);
}

void bed_stop_all(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int ch = 0; ch < CH_COUNT; ch++) {
        stop_locked(ch);
    }
    xSemaphoreGive(s_mutex);
}
