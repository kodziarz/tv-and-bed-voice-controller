#include "selftest.h"

#include <stdarg.h>
#include <stdio.h>
#include "app_config.h"
#include "audio.h"
#include "bed.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "fault.h"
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
static bool s_aborted;

static const char *const k_prompts[] = {
    PROMPT_EXECUTING, PROMPT_ENTER_NUMBER, PROMPT_DO_YOU_CONFIRM, PROMPT_CANCELED,
    PROMPT_PROGRAMMING_TV, PROMPT_PROGRAMMING_DONE, PROMPT_NOT_PROGRAMMED,
    PROMPT_SAVING_LOGS, PROMPT_LOGS_SAVED, PROMPT_LOGS_SAVE_ERROR, PROMPT_ALL_STOPPED,
    PROMPT_TEST_AUDIO_PLAYER, PROMPT_TEST_VOICE_MODULE, PROMPT_TEST_IR_LOOPBACK, PROMPT_TEST_IR_CODES,
    PROMPT_TEST_BED_OUTPUTS, PROMPT_TEST_OK, PROMPT_TEST_WARNING, PROMPT_TEST_FAILED,
    PROMPT_TEST_ALL_PASSED, PROMPT_TEST_SOME_FAILED, PROMPT_BEEP, PROMPT_CHIME, PROMPT_TEST_PROGRESS,
    PROMPT_FAIL_VOICE_MODULE, PROMPT_FAIL_INFRARED, PROMPT_FAIL_BUTTON,
};
static const char *const k_ir_prompts[] = PROMPT_IR_BUTTONS;

#define PROMPT_COUNT (sizeof(k_prompts) / sizeof(k_prompts[0]) + sizeof(k_ir_prompts) / sizeof(k_ir_prompts[0]))

int selftest_prompt_count(void)
{
    return PROMPT_COUNT;
}

/* The button press is consumed when read, so remember it. */
static bool aborted(void)
{
    if (!s_aborted && s_abort && s_abort()) {
        s_aborted = true;
    }
    return s_aborted;
}

/* ------------------------------------------------------- announcements -- */

static void announce(const char *prompt)
{
    audio_play(prompt);
    vTaskDelay(pdMS_TO_TICKS(150));
}

static void announce_test(int no, const char *name, const char *prompt)
{
    ESP_LOGI(TAG, "---------------------------------------------------------");
    ESP_LOGI(TAG, "TEST %d: %s", no, name);
    announce(prompt);
}

/* fault: whose message to play on failure, FAULT_COUNT = the general one */
static void vfinish_test(const char *name, result_t res, fault_t fault, const char *fmt, va_list ap)
{
    char detail[160];
    vsnprintf(detail, sizeof(detail), fmt, ap);

    if (s_count < MAX_TESTS) {
        s_results[s_count].name = name;
        s_results[s_count].res = res;
        snprintf(s_results[s_count].detail, sizeof(s_results[s_count].detail), "%s", detail);
        s_count++;
    }
    switch (res) {
    case RES_OK:
        ESP_LOGI(TAG, "RESULT %s: OK - %s", name, detail);
        announce(PROMPT_TEST_OK);
        break;
    case RES_WARN:
        ESP_LOGW(TAG, "RESULT %s: WARNING - %s", name, detail);
        announce(PROMPT_TEST_WARNING);
        break;
    case RES_FAIL:
        ESP_LOGE(TAG, "RESULT %s: FAILED - %s", name, detail);
        if (fault != FAULT_COUNT) {
            fault_set(fault, true, detail);
            if (audio_play(fault_prompt(fault))) {
                fault_spoken(fault, true);   /* do not repeat it after the self-test */
                vTaskDelay(pdMS_TO_TICKS(150));
                break;
            }
        }
        announce(PROMPT_TEST_FAILED);
        break;
    case RES_SKIP:
        ESP_LOGI(TAG, "RESULT %s: skipped - %s", name, detail);
        break;
    }
}

static void finish_test(const char *name, result_t res, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfinish_test(name, res, FAULT_COUNT, fmt, ap);
    va_end(ap);
}

/* The peripheral is unusable: FAILED, announced with its own message. */
static void fail_test(const char *name, fault_t fault, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfinish_test(name, RES_FAIL, fault, fmt, ap);
    va_end(ap);
}

/* --------------------------------------------------------------- tests -- */

static void test_speaker(void)
{
    const char *name = "Speaker";
    ESP_LOGI(TAG, "---------------------------------------------------------");
    ESP_LOGI(TAG, "TEST 1: speaker - DFPlayer plays a three-note chime");
    ESP_LOGI(TAG, "  listen: three clean rising notes; buzzing or crackling = power / wiring / speaker problem");
    if (audio_play(PROMPT_CHIME)) {
        finish_test(name, RES_OK, "chime played (check by ear)");
    } else {
        finish_test(name, RES_FAIL, "DFPlayer did not start playing (power, RX wiring, SD card, file %s)",
                    PROMPT_CHIME);
    }
}

static void test_audio_player(void)
{
    const char *name = "DFPlayer";
    announce_test(2, "DFPlayer Mini: UART, SD card, prompt files", PROMPT_TEST_AUDIO_PLAYER);
    audio_status_t st = audio_player_check();
    const char *busy_problem = audio_busy_problem();
    if (busy_problem) {
        ESP_LOGW(TAG, "  BUSY (GPIO%d): %s", PIN_DFPLAYER_BUSY, busy_problem);
    } else {
        ESP_LOGI(TAG, "  BUSY (GPIO%d): OK, LOW during playback", PIN_DFPLAYER_BUSY);
    }

    int ok = 0, checked = 0;
#if SELFTEST_CHECK_ALL_PROMPTS
    ESP_LOGI(TAG, "  checking %d prompt files at volume 0 - the speaker is SILENT for about %d s:",
             (int)PROMPT_COUNT, (int)PROMPT_COUNT * 7 / 10);
    const size_t n = sizeof(k_prompts) / sizeof(k_prompts[0]);
    for (size_t i = 0; i < PROMPT_COUNT && !aborted(); i++, checked++) {
        ok += audio_check_prompt(i < n ? k_prompts[i] : k_ir_prompts[i - n]);
#if SELFTEST_PROGRESS_EVERY > 0
        if ((i + 1) % SELFTEST_PROGRESS_EVERY == 0 && i + 1 < PROMPT_COUNT) {
            ESP_LOGI(TAG, "  %d/%d files checked", (int)(i + 1), (int)PROMPT_COUNT);
            announce(PROMPT_TEST_PROGRESS);
        }
#endif
    }
#endif
    if (checked > 0 && ok == 0) {
        finish_test(name, RES_FAIL, "no prompt can be played (5V, RX wiring, SD card inserted? /mp3 folder?)");
    } else if (ok < checked) {
        finish_test(name, RES_WARN, "%d/%d prompt files playable (see list above)", ok, checked);
    } else if (!st.online) {
        finish_test(name, RES_WARN, "%d/%d prompts playable, but no UART answer (TX pin 3 -> GPIO%d, optional)",
                    ok, checked, PIN_DFPLAYER_RX);
    } else if (busy_problem) {
        finish_test(name, RES_WARN, "%d/%d prompts playable; BUSY wire: %s", ok, checked, busy_problem);
    } else {
        finish_test(name, RES_OK, "answers, %d files on the card, %d/%d prompts playable", st.files, ok, checked);
    }
}

static void test_voice_module(void)
{
    const char *name = "Voice module";
    announce_test(3, "voice module SEN0539 (I2C)", PROMPT_TEST_VOICE_MODULE);
    if (sen0539_check() != ESP_OK) {
        fail_test(name, FAULT_VOICE_MODULE, "no answer at 0x%02X (I2C switch, SDA GPIO%d, SCL GPIO%d)",
                  SEN0539_I2C_ADDR, PIN_I2C_SDA, PIN_I2C_SCL);
    } else if (!sen0539_reads_ok()) {
        fail_test(name, FAULT_VOICE_MODULE, "answers at 0x%02X, but register reads do not work", SEN0539_I2C_ADDR);
    } else {
        finish_test(name, RES_OK, "answers on I2C address 0x%02X", SEN0539_I2C_ADDR);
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
    if (r.frames_matched > 0) {
        fault_set(FAULT_IR, false, "loopback test passed");
    }
    if (ok) {
        finish_test(name, RES_OK, "%d/%d frames correct, worst %+d/%+d us", r.frames_matched,
                    r.frames_sent, r.worst_mark_dev_us, r.worst_space_dev_us);
    } else if (r.frames_matched > 0) {
        finish_test(name, RES_WARN, "%d/%d frames correct: %s", r.frames_matched, r.frames_sent, hint);
    } else {
        fail_test(name, FAULT_IR, "%d/%d received, 0 correct: %s", r.frames_received, r.frames_sent, hint);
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
    s_aborted = false;
    s_count = 0;

    ESP_LOGI(TAG, "#########################################################");
    ESP_LOGI(TAG, "#                 SELF-TEST STARTED                     #");
    ESP_LOGI(TAG, "#   (short button press aborts between tests)           #");
    ESP_LOGI(TAG, "#########################################################");

    void (*const steps[])(void) = {
        test_speaker, test_audio_player, test_voice_module, test_ir_loopback,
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
    if (fault_active(FAULT_BUTTON)) {
        fail_test("Button", FAULT_BUTTON, "stuck pressed, or GPIO%d shorted to GND", PIN_BUTTON);
    } else if (s_count < MAX_TESTS) {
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

    if (failed == 0) {
        announce(PROMPT_TEST_ALL_PASSED);
    } else {
        announce(PROMPT_TEST_SOME_FAILED);
    }
    return failed;
}
