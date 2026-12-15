/*
 * TV & bed voice controller - ESP32 + DFRobot SEN0539.
 * All tunable values: app_config.h
 *
 * Boot: initialise every peripheral, check what can be checked and print a
 * summary, then start the voice state machine.
 */
#include "app_config.h"
#include "audio.h"
#include "bed.h"
#include "button.h"
#include "esp_log.h"
#include "fault.h"
#include "ir.h"
#include "logbuf.h"
#include "logstore.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "selftest.h"
#include "sen0539.h"
#include "tv_actions.h"
#include "voice_sm.h"
#include "web.h"
#include "esp_heap_caps.h"

static const char *TAG = "main";


void app_main(void)
{
    /* Solenoid gates low before anything else (GPIO14 toggles at boot). */
    bed_outputs_safe();
    logbuf_init();                /* from here on, log lines can be saved */

    ESP_LOGI(TAG, "======== TV & bed voice controller starting ========");

    /* --- NVS (stored IR codes) --- */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erasing (%s) - stored IR codes are lost", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* --- Saved logs (flash) --- */
    bool logs_ok = logstore_init();

    /* --- Solenoid MOSFETs --- */
    bed_init();

    /* --- IR --- */
    ESP_ERROR_CHECK(ir_init());
    ir_rx_pin_state_t rx_pin = ir_check_receiver_pin();
#if IR_LOOPBACK_TEST_AT_BOOT
    ir_loopback_result_t loop;
    bool loopback = ir_loopback_test(&loop);
    if (loop.frames_matched == 0) {
        ESP_LOGW(TAG, "no correct IR test frame - repeating the test once");
        loopback = ir_loopback_test(&loop);
    }
    if (loop.frames_matched == 0) {
        fault_set(FAULT_IR, true, ir_loopback_hint(&loop, rx_pin));
    }
#endif
    int ir_programmed = 0;
    for (int b = 0; b < IR_BTN_COUNT; b++) {
        ir_programmed += ir_is_programmed(b);
    }
    tv_actions_init();

    /* --- Volume set with "Set module volume" (else the app_config.h values) --- */
    {
        nvs_handle_t h;
        uint8_t pct;
        if (nvs_open(VOLUME_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
            if (nvs_get_u8(h, VOLUME_NVS_KEY, &pct) == ESP_OK && pct <= 100) {
                ESP_LOGI(TAG, "volume %u%% (set by voice) for the voice module and the DFPlayer", pct);
                audio_set_volume_percent(pct);
                sen0539_set_volume_percent(pct);   /* applied by sen0539_init() */
            }
            nvs_close(h);
        }
    }

    /* --- DFPlayer Mini (prompts + speaker) --- */
    audio_init();
    audio_status_t player = audio_player_check();
    bool beep_ok = false;
#if BOOT_BEEP_ENABLE
    ESP_LOGI(TAG, "playing test beep - you should hear it");
    beep_ok = audio_play(PROMPT_BEEP);
#endif

    /* --- Voice module --- */
    bool voice_ok = sen0539_init() == ESP_OK;

    /* --- Button --- */
    bool button_ok = button_init(voice_sm_button_event);

    /* --- Summary --- */
    ESP_LOGI(TAG, "================ PERIPHERAL CHECK ================");
    if (voice_ok && !sen0539_reads_ok()) {
        ESP_LOGE(TAG, "Voice module SEN0539 (I2C 0x%02X)  : answers, but REGISTER READS RETURN 0 - "
                 "commands will not be seen (see sen0539 lines above)", SEN0539_I2C_ADDR);
    } else if (voice_ok) {
        ESP_LOGI(TAG, "Voice module SEN0539 (I2C 0x%02X)  : OK", SEN0539_I2C_ADDR);
    } else {
        ESP_LOGE(TAG, "Voice module SEN0539 (I2C 0x%02X)  : NOT RESPONDING (will keep retrying)",
                 SEN0539_I2C_ADDR);
    }
    if (player.online) {
        ESP_LOGI(TAG, "DFPlayer Mini (UART GPIO%d/%d)    : OK, volume %d/30", PIN_DFPLAYER_TX, PIN_DFPLAYER_RX,
                 player.volume);
    } else if (beep_ok) {
        ESP_LOGW(TAG, "DFPlayer Mini (UART GPIO%d/%d)    : plays, but does not answer (TX wire is optional)",
                 PIN_DFPLAYER_TX, PIN_DFPLAYER_RX);
    } else {
        ESP_LOGE(TAG, "DFPlayer Mini (UART GPIO%d/%d)    : NOT RESPONDING - no voice prompts", PIN_DFPLAYER_TX,
                 PIN_DFPLAYER_RX);
    }
    if (player.files >= selftest_prompt_count()) {
        ESP_LOGI(TAG, "Files on the DFPlayer's SD card  : %d (%d needed)", player.files, selftest_prompt_count());
    } else {
        ESP_LOGW(TAG, "Files on the DFPlayer's SD card  : %d (%d needed; -1 = unknown) - run the self-test for a list",
                 player.files, selftest_prompt_count());
    }
#if BOOT_BEEP_ENABLE
    const char *busy_problem = beep_ok ? audio_busy_problem() : NULL;
    if (busy_problem) {
        ESP_LOGW(TAG, "DFPlayer BUSY (GPIO%d)            : %s (prompts work without it)", PIN_DFPLAYER_BUSY,
                 busy_problem);
    } else if (beep_ok) {
        ESP_LOGI(TAG, "DFPlayer BUSY (GPIO%d)            : OK", PIN_DFPLAYER_BUSY);
    }
    if (beep_ok) {
        ESP_LOGI(TAG, "Speaker                          : beep played - did you hear it?");
    } else {
        ESP_LOGE(TAG, "Speaker                          : beep NOT played (see audio lines above)");
    }
#endif
#if IR_LOOPBACK_TEST_AT_BOOT
    if (loopback) {
        ESP_LOGI(TAG, "IR LED GPIO%d -> receiver GPIO%d    : OK (%d/%d test frames correct)",
                 PIN_IR_TX, PIN_IR_RX, loop.frames_matched, loop.frames_sent);
    } else {
        ESP_LOGE(TAG, "IR LED GPIO%d -> receiver GPIO%d    : FAILED (%d/%d received, %d correct) - %s",
                 PIN_IR_TX, PIN_IR_RX, loop.frames_received, loop.frames_sent, loop.frames_matched,
                 ir_loopback_hint(&loop, rx_pin));
    }
#else
    ESP_LOGI(TAG, "IR LED -> receiver loopback       : not tested (IR_LOOPBACK_TEST_AT_BOOT = 0)");
    (void)rx_pin;
#endif
    if (ir_programmed == IR_BTN_COUNT) {
        ESP_LOGI(TAG, "Stored IR codes                  : %d/%d", ir_programmed, IR_BTN_COUNT);
    } else {
        ESP_LOGW(TAG, "Stored IR codes                  : %d/%d - say \"Remote programming\"",
                 ir_programmed, IR_BTN_COUNT);
    }
    ESP_LOGI(TAG, "Solenoid MOSFETs (GPIO%d/%d/%d/%d) : outputs OFF; cannot be detected",
             PIN_BED_UP, PIN_BED_DOWN, PIN_BACK_UP, PIN_BACK_DOWN);
    if (button_ok) {
        ESP_LOGI(TAG, "Push button (GPIO%d)              : OK (released)", PIN_BUTTON);
    } else {
        ESP_LOGW(TAG, "Push button (GPIO%d)              : PRESSED AT BOOT - stuck or shorted?", PIN_BUTTON);
    }
    bool web_ok = web_start();
    if (web_ok) {
        ESP_LOGI(TAG, "WiFi + web page                  : OK - WiFi \"%s\", http://192.168.4.1", WIFI_AP_SSID);
    } else {
        ESP_LOGW(TAG, "WiFi + web page                  : not running");
    }
    if (logs_ok) {
        ESP_LOGI(TAG, "Log storage (flash)              : OK - say \"Save logs\"");
    } else {
        ESP_LOGE(TAG, "Log storage (flash)              : NOT AVAILABLE (see logstore lines above)");
    }
    ESP_LOGI(TAG, "Free RAM                         : %u bytes (largest block %u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    ESP_LOGI(TAG, "==================================================");
    ESP_LOGI(TAG, "hold the button %d s for the full self-test (announced on the speaker)",
             BUTTON_LONG_PRESS_MS / 1000);

    voice_sm_start();
}
