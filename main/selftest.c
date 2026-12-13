#include "selftest.h"

#include <stdarg.h>
#include <stdio.h>
#include "app_config.h"
#include "audio.h"
#include "bed.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ir.h"
#include "sen0539.h"

static const char *TAG = "selftest";

typedef enum { RES_OK, RES_WARN, RES_FAIL, RES_SKIP } result_t;
static const char *const k_res_names[] = { "OK", "WARNING", "FAILED", "SKIPPED" };

#define MAX_TESTS 8
static struct {
    const char *name;
    result_t res;
    char detail[160];
} s_results[MAX_TESTS];
static int s_count;
static selftest_abort_fn s_abort;

static const char *const k_prompts[] = {
    PROMPT_EXECUTING, PROMPT_ENTER_NUMBER, PROMPT_DO_YOU_CONFIRM, PROMPT_CANCELED,
    PROMPT_PROGRAMMING_TV, PROMPT_PROGRAMMING_DONE, PROMPT_NOT_PROGRAMMED,
    PROMPT_TEST_SD_CARD, PROMPT_TEST_VOICE_MODULE, PROMPT_TEST_IR_LOOPBACK, PROMPT_TEST_IR_CODES,
    PROMPT_TEST_BED_OUTPUTS, PROMPT_TEST_OK, PROMPT_TEST_WARNING, PROMPT_TEST_FAILED,
    PROMPT_TEST_ALL_PASSED, PROMPT_TEST_SOME_FAILED,
};
static const char *const k_ir_prompts[] = PROMPT_IR_BUTTONS;

void selftest_check_prompt_files(int *ok, int *total)
{
    *ok = *total = 0;
    if (!audio_sd_ok()) {
        return;
    }
    ESP_LOGI(TAG, "checking prompt files:");
    for (size_t i = 0; i < sizeof(k_prompts) / sizeof(k_prompts[0]); i++, (*total)++) {
        *ok += audio_check_prompt(k_prompts[i]);
    }
    for (size_t i = 0; i < sizeof(k_ir_prompts) / sizeof(k_ir_prompts[0]); i++, (*total)++) {
        *ok += audio_check_prompt(k_ir_prompts[i]);
    }
}

/* ------------------------------------------------------- announcements -- */

static void tones(const audio_tone_t *t, size_t n)
{
    audio_play_tones(t, n, SELFTEST_TONE_LEVEL_PCT);
}

/* Play a prompt; fall back to a tone pattern if it cannot be played. */
static void announce(const char *path, const audio_tone_t *fallback, size_t n)
{
    if (!audio_play(path)) {
        tones(fallback, n);
    }
    vTaskDelay(pdMS_TO_TICKS(150));
}

static void announce_test(int no, const char *name, const char *prompt)
{
    static const audio_tone_t ping[] = { { 660, 120 } };
    ESP_LOGI(TAG, "---------------------------------------------------------");
    ESP_LOGI(TAG, "TEST %d: %s", no, name);
    announce(prompt, ping, 1);
}

static void finish_test(const char *name, result_t res, const char *fmt, ...)
{
    static const audio_tone_t ok[] = { { 880, 120 }, { 0, 60 }, { 1320, 160 } };
    static const audio_tone_t warn[] = { { 660, 150 }, { 0, 80 }, { 660, 150 } };
    static const audio_tone_t fail[] = { { 300, 600 } };

    char detail[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);

    if (s_count < MAX_TESTS) {
        s_results[s_count].name = name;
        s_results[s_count].res = res;
        snprintf(s_results[s_count].detail, sizeof(s_results[s_count].detail), "%s", detail);
        s_count++;
    }
    switch (res) {
    case RES_OK:
        ESP_LOGI(TAG, "RESULT %s: OK - %s", name, detail);
        announce(PROMPT_TEST_OK, ok, 3);
        break;
    case RES_WARN:
        ESP_LOGW(TAG, "RESULT %s: WARNING - %s", name, detail);
        announce(PROMPT_TEST_WARNING, warn, 3);
        break;
    case RES_FAIL:
        ESP_LOGE(TAG, "RESULT %s: FAILED - %s", name, detail);
        announce(PROMPT_TEST_FAILED, fail, 1);
        break;
    case RES_SKIP:
        ESP_LOGI(TAG, "RESULT %s: skipped - %s", name, detail);
        break;
    }
}

static bool aborted(void)
{
    return s_abort && s_abort();
}

/* --------------------------------------------------------------- tests -- */

static void test_speaker(void)
{
    ESP_LOGI(TAG, "---------------------------------------------------------");
    ESP_LOGI(TAG, "TEST 1: speaker / amplifier MAX98357A - three-note chime (C5 E5 G5, sine, %d%% level)",
             SELFTEST_TONE_LEVEL_PCT);
    ESP_LOGI(TAG, "  listen: three clean rising notes; buzzing or crackling = wiring / gain / speaker problem");
    const audio_tone_t chime[] = {
        { 523, SELFTEST_CHIME_NOTE_MS }, { 0, 80 },
        { 659, SELFTEST_CHIME_NOTE_MS }, { 0, 80 },
        { 784, SELFTEST_CHIME_NOTE_MS * 2 },
    };
    tones(chime, sizeof(chime) / sizeof(chime[0]));
    /* Output only: no electrical feedback is possible. */
    if (s_count < MAX_TESTS) {
        s_results[s_count].name = "Speaker";
        s_results[s_count].res = RES_OK;
        snprintf(s_results[s_count].detail, sizeof(s_results[0].detail), "chime played (check by ear)");
        s_count++;
    }
    vTaskDelay(pdMS_TO_TICKS(400));
}

static void test_sd(void)
{
    const char *name = "SD card";
    announce_test(2, "SD card reader + prompt files", PROMPT_TEST_SD_CARD);
    if (!audio_sd_check()) {
        finish_test(name, RES_FAIL, "card not readable (inserted? FAT32? CS=GPIO%d)", PIN_SD_CS);
        return;
    }
    int ok, total;
    selftest_check_prompt_files(&ok, &total);
    if (ok == total) {
        finish_test(name, RES_OK, "card readable, %d/%d prompt files valid", ok, total);
    } else {
        finish_test(name, RES_WARN, "card readable, only %d/%d prompt files valid", ok, total);
    }
}

static void test_voice_module(void)
{
    const char *name = "Voice module";
    announce_test(3, "voice module SEN0539 (I2C)", PROMPT_TEST_VOICE_MODULE);
    if (sen0539_check() == ESP_OK) {
        finish_test(name, RES_OK, "answers on I2C address 0x%02X", SEN0539_I2C_ADDR);
    } else {
        finish_test(name, RES_FAIL, "no answer at 0x%02X (I2C switch, SDA GPIO%d, SCL GPIO%d)",
                    SEN0539_I2C_ADDR, PIN_I2C_SDA, PIN_I2C_SCL);
    }
    sen0539_flush();
}

static void test_ir_loopback(void)
{
    const char *name = "IR TX -> RX";
    announce_test(4, "infrared: transmitter LED -> receiver TSOP4838 (loopback)", PROMPT_TEST_IR_LOOPBACK);

    ir_rx_pin_state_t pin = ir_check_receiver_pin();
    static const char *const pin_txt[] = {
        "idles high", "not driven", "STUCK LOW", "toggling",
    };
    ESP_LOGI(TAG, "  receiver output (GPIO%d) %s", PIN_IR_RX, pin_txt[pin]);

    ir_loopback_result_t r;
    bool ok = ir_loopback_test(&r);
    const char *hint = ir_loopback_hint(&r, pin);
    if (ok) {
        finish_test(name, RES_OK, "%d/%d frames correct, worst %+d/%+d us", r.frames_matched,
                    r.frames_sent, r.worst_mark_dev_us, r.worst_space_dev_us);
    } else if (r.frames_matched > 0) {
        finish_test(name, RES_WARN, "%d/%d frames correct: %s", r.frames_matched, r.frames_sent, hint);
    } else {
        finish_test(name, RES_FAIL, "%d/%d received, 0 correct: %s", r.frames_received, r.frames_sent, hint);
    }
}

static void test_ir_codes(void)
{
    const char *name = "IR codes";
    announce_test(5, "stored TV remote codes", PROMPT_TEST_IR_CODES);
    ir_log_table();
    int n = 0;
    for (int b = 0; b < IR_BTN_COUNT; b++) {
        n += ir_is_programmed(b);
    }
    if (n == IR_BTN_COUNT) {
        finish_test(name, RES_OK, "all %d buttons programmed", n);
    } else {
        finish_test(name, RES_WARN, "%d/%d buttons programmed - say \"Remote programming\"", n, IR_BTN_COUNT);
    }
}

static void test_bed_outputs(void)
{
    const char *name = "Bed outputs";
#if SELFTEST_PULSE_SOLENOIDS
    announce_test(6, "solenoid outputs (4 short clicks)", PROMPT_TEST_BED_OUTPUTS);
    static const struct { bed_axis_t a; bed_dir_t d; } order[] = {
        { BED_AXIS_BED, BED_DIR_UP }, { BED_AXIS_BED, BED_DIR_DOWN },
        { BED_AXIS_BACK, BED_DIR_UP }, { BED_AXIS_BACK, BED_DIR_DOWN },
    };
    for (int i = 0; i < 4 && !aborted(); i++) {
        ESP_LOGI(TAG, "  [%d/4] %s: %d ms pulse - listen for a click", i + 1,
                 bed_output_name(order[i].a, order[i].d), SELFTEST_SOLENOID_PULSE_MS);
        bed_move_ms(order[i].a, order[i].d, SELFTEST_SOLENOID_PULSE_MS);
        vTaskDelay(pdMS_TO_TICKS(SELFTEST_SOLENOID_PULSE_MS + SELFTEST_SOLENOID_GAP_MS));
    }
    bed_stop_all();
    finish_test(name, RES_OK, "4 pulses sent (check by ear: 4 clicks, in order bed up/down, back up/down)");
#else
    ESP_LOGI(TAG, "---------------------------------------------------------");
    ESP_LOGI(TAG, "TEST 6: solenoid outputs");
    finish_test(name, RES_SKIP, "disabled (SELFTEST_PULSE_SOLENOIDS = 0)");
#endif
}

/* ---------------------------------------------------------------- main -- */

int selftest_run(selftest_abort_fn should_abort)
{
    s_abort = should_abort;
    s_count = 0;

    ESP_LOGI(TAG, "#########################################################");
    ESP_LOGI(TAG, "#                 SELF-TEST STARTED                     #");
    ESP_LOGI(TAG, "#   (short button press aborts between tests)           #");
    ESP_LOGI(TAG, "#########################################################");

    void (*const steps[])(void) = {
        test_speaker, test_sd, test_voice_module, test_ir_loopback,
        test_ir_codes, test_bed_outputs,
    };
    bool was_aborted = false;
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        if (aborted()) {
            was_aborted = true;
            break;
        }
        steps[i]();
    }
    if (s_count < MAX_TESTS) {
        s_results[s_count].name = "Button";
        s_results[s_count].res = RES_OK;
        snprintf(s_results[s_count].detail, sizeof(s_results[0].detail), "long press detected (GPIO%d)",
                 PIN_BUTTON);
        s_count++;
    }

    int failed = 0, warnings = 0;
    ESP_LOGI(TAG, "=================== SELF-TEST SUMMARY ===================");
    for (int i = 0; i < s_count; i++) {
        failed += s_results[i].res == RES_FAIL;
        warnings += s_results[i].res == RES_WARN;
        esp_log_level_t lvl = s_results[i].res == RES_FAIL ? ESP_LOG_ERROR
                            : s_results[i].res == RES_WARN ? ESP_LOG_WARN : ESP_LOG_INFO;
        ESP_LOG_LEVEL(lvl, TAG, "  %-15s %-8s %s", s_results[i].name, k_res_names[s_results[i].res],
                      s_results[i].detail);
    }
    if (was_aborted) {
        ESP_LOGW(TAG, "  ABORTED by button press - remaining tests not run");
    }
    ESP_LOGI(TAG, "  %d failed, %d warning(s)", failed, warnings);
    ESP_LOGI(TAG, "=========================================================");

    static const audio_tone_t all_ok[] = { { 523, 150 }, { 659, 150 }, { 784, 150 }, { 1047, 300 } };
    static const audio_tone_t some_fail[] = { { 440, 250 }, { 0, 80 }, { 300, 500 } };
    if (failed == 0) {
        announce(PROMPT_TEST_ALL_PASSED, all_ok, 4);
    } else {
        announce(PROMPT_TEST_SOME_FAILED, some_fail, 3);
    }
    return failed;
}
