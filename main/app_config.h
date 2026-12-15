/*
 * app_config.h - ALL user-tunable values live here.
 *
 * Timings, limits, delays, pin numbers, voice-command IDs and audio prompt
 * file names. Nothing else in the project should need editing for normal
 * tuning.
 */
#pragma once

#include "driver/gpio.h"

/* =========================================================================
 *  1. PINS  (see docs/circuit-scheme-B.txt)
 * ========================================================================= */
/* SEN0539 voice module (I2C) */
#define PIN_I2C_SDA GPIO_NUM_21
#define PIN_I2C_SCL GPIO_NUM_22

/* MOSFET modules -> solenoids (bed) */
#define PIN_BED_UP GPIO_NUM_25    /* LR7843 #1 */
#define PIN_BED_DOWN GPIO_NUM_27  /* LR7843 #2 */
#define PIN_BACK_UP GPIO_NUM_14   /* LR7843 #3 */
#define PIN_BACK_DOWN GPIO_NUM_13 /* LR7843 #4 */

/* Infrared */
#define PIN_IR_RX GPIO_NUM_16 /* TSOP4838 OUT */
#define PIN_IR_TX GPIO_NUM_4  /* 2N2222A base (via 1k) */

/* Push button (to GND, internal pull-up) */
#define PIN_BUTTON GPIO_NUM_17

/* DFPlayer Mini (UART) */
#define PIN_DFPLAYER_TX GPIO_NUM_26   /* -> 1k -> DFPlayer RX (pin 2)          */
#define PIN_DFPLAYER_RX GPIO_NUM_32   /* <- DFPlayer TX (pin 3), optional      */
#define PIN_DFPLAYER_BUSY GPIO_NUM_33 /* <- DFPlayer BUSY (pin 16), LOW = playing */

/* =========================================================================
 *  2. VOICE STATE-MACHINE TIMEOUTS  (milliseconds)
 * ========================================================================= */
/* ENTERING_NUMBER: no digit at all after "Enter number" -> "Canceled" + sleep */
#define TIMEOUT_NO_DIGIT_MS 5000
/* ENTERING_NUMBER: silence after >= 1 digit -> "Do you confirm?" */
#define TIMEOUT_DIGIT_SILENCE_MS 3500
/* AWAITING_CONFIRMATION: silence after each "Do you confirm?" */
#define TIMEOUT_CONFIRMATION_MS 4500
/* How many times "Do you confirm?" is asked before giving up */
#define CONFIRMATION_MAX_PROMPTS 2
/* PROGRAMMING_IR: max wait for a remote button press per step */
#define TIMEOUT_IR_LEARN_MS 13000

/* Echo guard: SEN0539 results are discarded while a prompt plays and for
 * this long afterwards. */
#define ECHO_GUARD_MS 200

/* How often the SEN0539 CMDID register is polled. */
#define SEN0539_POLL_INTERVAL_MS 100

/* =========================================================================
 *  3. COMMAND LIMITS  (value range and max spoken digits)
 * ========================================================================= */
#define LIMIT_BED_MAX_DIGITS 2
#define LIMIT_BED_MIN_S 1
#define LIMIT_BED_MAX_S 20

#define LIMIT_BACK_MAX_DIGITS 2
#define LIMIT_BACK_MIN_S 1
#define LIMIT_BACK_MAX_S 15

#define LIMIT_CHANNEL_MAX_DIGITS 3
#define LIMIT_CHANNEL_MIN 0
#define LIMIT_CHANNEL_MAX 999

#define LIMIT_VOLUME_MAX_DIGITS 2
#define LIMIT_VOLUME_MIN_STEPS 1
#define LIMIT_VOLUME_MAX_STEPS 25

/* "Set module volume" <percent>: voice module + DFPlayer volume. Below the
 * minimum the prompts could not be heard any more. */
#define LIMIT_MODULE_VOLUME_MAX_DIGITS 3
#define LIMIT_MODULE_VOLUME_MIN 10
#define LIMIT_MODULE_VOLUME_MAX 100

/* A spoken value of 0 cancels these commands (spec: bed / back / volume). */
#define ZERO_CANCELS_BED 1
#define ZERO_CANCELS_BACK 1
#define ZERO_CANCELS_VOLUME 1
#define ZERO_CANCELS_MODULE_VOLUME 1
/* Where the spoken module volume is kept */
#define VOLUME_NVS_NAMESPACE "settings"
#define VOLUME_NVS_KEY "volume"

/* =========================================================================
 *  4. TV / IR TIMING
 * ========================================================================= */
/* Delay between consecutive VOL+/VOL- IR presses ("Increase volume by N") */
#define VOLUME_STEP_DELAY_MS 300
/* Delay between digits when sending a channel number ("Change channel to N") */
#define CHANNEL_DIGIT_DELAY_MS 400

/* Each IR press is sent as this many frames, separated by the gap below.
 * 1 works for most TVs; some need 2-3. */
#define IR_TX_FRAMES_PER_PRESS 1
#define IR_TX_FRAME_GAP_MS 40

#define IR_CARRIER_HZ 38000
#define IR_CARRIER_DUTY 0.33f

/* Matching tolerance used to recognise NEC / Samsung frames (percent). */
#define IR_DECODE_TOLERANCE_PCT 30
/* Captured frames with fewer mark/space pulses than this are treated as noise
 * (also rejects NEC "repeat" frames). */
#define IR_LEARN_MIN_PULSES 15

/* =========================================================================
 *  5. BED (SOLENOID) DRIVE
 * ========================================================================= */
/* Pause between stopping one direction and starting the opposite one. */
#define BED_DIRECTION_DEAD_TIME_MS 300
/* 1 = bed and back may move at the same time, 0 = starting one stops the other */
#define BED_ALLOW_SIMULTANEOUS_AXES 1

/* Optional solenoid hold-current reduction. The solenoid is pulled in at
 * 100 % for BED_PULL_IN_MS, then held at BED_HOLD_DUTY_PERCENT.
 * 100 = plain on/off (no PWM). */
#define BED_HOLD_DUTY_PERCENT 100
#define BED_PULL_IN_MS 300
#define BED_PWM_FREQ_HZ 1000

/* =========================================================================
 *  6. PUSH BUTTON
 * ========================================================================= */
#define BUTTON_DEBOUNCE_MS 30
/* Hold this long to start the self-test sequence (section 10). */
#define BUTTON_LONG_PRESS_MS 3000
/* Pressed without a break for this long = stuck or shorted (section 11). */
#define BUTTON_STUCK_MS 15000
/* Any press immediately stops the solenoids and pending IR sequences;
 * a short press also cancels the active voice dialog. */

/* =========================================================================
 *  7. SEN0539 (DFRobot DF2301Q) VOICE MODULE
 * ========================================================================= */
#define SEN0539_I2C_ADDR 0x64
#define SEN0539_I2C_FREQ_HZ 100000
/* Max time for one I2C transfer (the IDF "software timeout"). */
#define SEN0539_I2C_TIMEOUT_MS 200
/* How long the module may hold SCL low (clock stretching) before the
 * hardware gives up. ESP32 maximum is ~13000 us. */
#define SEN0539_I2C_SCL_WAIT_US 10000
/* At boot keep retrying this long - the module boots slower than the ESP32. */
#define SEN0539_BOOT_WAIT_MS 8000
/* While the module is offline, retry this often instead of every poll. */
#define SEN0539_OFFLINE_RETRY_MS 1000
/* 1 = also show the IDF I2C driver's own error lines (very noisy). */
#define SEN0539_I2C_DRIVER_LOGS 0
/* At boot, write the wake time and try read methods (STOP / repeated START /
 * STOP + pause) at these clock speeds until one reads the value back. */
#define SEN0539_AUTO_DETECT_READ_MODE 1
#define SEN0539_CAL_SPEEDS_HZ {100000, 50000, 20000}
#define SEN0539_CAL_WRITE_SETTLE_MS 100
/* Log every non-zero value read from the command register, before any
 * interpretation (shows whether the module reports anything at all). */
#define SEN0539_LOG_RAW_IDS 1
/* Print poll statistics (reads / errors / IDs) this often; 0 = off. */
#define SEN0539_POLL_STATS_INTERVAL_MS 30000
/* Warn if the voice poll loop has not run for this long (stuck task). */
#define SEN0539_POLL_STALL_WARN_MS 10000

/* Default wake window of the module (seconds). The software mirrors it to
 * know when the module has gone back to sleep. */
#define SEN0539_WAKE_TIME_S 15
/* Write SEN0539_WAKE_TIME_S to the module at boot if it differs. */
#define SEN0539_SET_WAKE_TIME_ON_BOOT 1

/* The module has no "go to sleep" command. Forced sleep is emulated by
 * shortening the wake time to SEN0539_FORCE_SLEEP_WAKE_S for
 * SEN0539_FORCE_SLEEP_HOLD_MS and then restoring it. Independently of this,
 * the software ignores everything but the wake word after a forced sleep.
 * Set to 0 to disable the hardware trick. */
#define SEN0539_FORCE_SLEEP_ENABLE 1
#define SEN0539_FORCE_SLEEP_WAKE_S 1
#define SEN0539_FORCE_SLEEP_HOLD_MS 1500

/* Volume of the module's own speaker, in % (set at boot and after a
 * reconnect; -1 = leave unchanged). "Set module volume" overrides this and
 * AUDIO_VOLUME_PERCENT; the spoken value is kept in NVS. Converted to the module's level range
 * SEN0539_VOLUME_LEVEL_MIN..MAX (DFRobot library: 1..7), so 50 % -> 4. */
#define SEN0539_VOLUME_PERCENT 20
#define SEN0539_VOLUME_LEVEL_MIN 1
#define SEN0539_VOLUME_LEVEL_MAX 7

/* Mute the module's own speaker so it does not talk over the DFPlayer
 * prompts (0 = leave as is, 1 = mute). */
#define SEN0539_MUTE_BUILTIN_SPEAKER 0

/* Connection monitoring: after this many failed reads in a row the module is
 * reported OFFLINE; while offline the error is repeated every ..._LOG_INTERVAL. */
#define SEN0539_OFFLINE_AFTER_ERRORS 5
#define SEN0539_OFFLINE_LOG_INTERVAL_MS 10000

/* After the wake window ran out naturally (not a forced sleep), accept a
 * command that still arrives - proof the module is in fact awake. */
#define ASLEEP_ACCEPT_CMDS_AFTER_TIMEOUT 1

/* ---- Command IDs reported by the module --------------------------------
 * Wake words: 1 = factory wake word, 2 = learned wake word.
 * Learned command words get IDs 5..21 in the order they were learned -
 * adjust these to match the order you used when teaching the module.
 * The compiler reports an error if two commands share an ID. */
#define SEN_ID_WAKE_DEFAULT 1
#define SEN_ID_WAKE_LEARNED 2

#define SEN_ID_CONFIRM 5         /*  1. "Confirm"                     */
#define SEN_ID_CANCEL 6          /*  2. "Cancel"                      */
#define SEN_ID_BED_UP 7          /*  3. "Bed up" <number>             */
#define SEN_ID_BED_DOWN 8        /*  4. "Bed down" <number>           */
#define SEN_ID_BACK_UP 9         /*  5. "Back up" <number>            */
#define SEN_ID_BACK_DOWN 10      /*  6. "Back down" <number>          */
#define SEN_ID_TURN_ON_TV 11     /*  7. "Turn on TV"                  */
#define SEN_ID_CHANNEL_UP 12     /*  8. "Channel up"                  */
#define SEN_ID_CHANNEL_DOWN 13   /*  9. "Channel down"                */
#define SEN_ID_CHANGE_CHANNEL 14 /* 10. "Change channel to" <number>  */
#define SEN_ID_VOLUME_UP_BY 15   /* 11. "Increase volume by" <number> */
#define SEN_ID_VOLUME_DOWN_BY 16 /* 12. "Decrease volume by" <number> */
#define SEN_ID_PROGRAM_REMOTE 17 /* 13. "Remote programming"          */
#define SEN_ID_SAVE_LOGS 18      /* 14. "Save logs" (section 12)      */
#define SEN_ID_HELP 19           /* 15. "Help!" - stops everything     */
#define SEN_ID_SET_MODULE_VOLUME 20 /* 16. "Set module volume" <percent> */

/* Built-in digit commands "zero" .. "nine": 10 consecutive IDs starting here
 * (this module reports them as 52..61). */
#define SEN_ID_DIGIT_ZERO 52

/* =========================================================================
 *  8. AUDIO PROMPTS  (DFPlayer Mini)
 * ========================================================================= */
/* Volume of prompts, 0..100 % of the DFPlayer's range (0..30); replaced by
 * the value of "Set module volume" once that has been used. */
#define AUDIO_VOLUME_PERCENT 20

/* After power-up / reset the player needs 1.5 - 3 s to read its card. */
#define DFPLAYER_BOOT_WAIT_MS 4000
/* Minimum pause between two commands. */
#define DFPLAYER_CMD_GAP_MS 100
/* Max wait for the answer to a query. */
#define DFPLAYER_REPLY_TIMEOUT_MS 500
/* Max time from the play command until the player reports playing. */
#define DFPLAYER_START_TIMEOUT_MS 1000
/* First status query after the play command, and the repeat interval. */
#define DFPLAYER_STATUS_DELAY_MS 200
/* BUSY must be LOW this long to count as playing (ignores glitches). */
#define DFPLAYER_BUSY_STABLE_MS 50
/* BUSY must stay HIGH this long before a prompt counts as finished. */
#define DFPLAYER_IDLE_STABLE_MS 80
/* Longest allowed prompt; stopped afterwards. */
#define DFPLAYER_MAX_PLAY_MS 15000

/* Prompt = "NNNN_name": NNNN is the file number on the DFPlayer's SD card
 * (/mp3/NNNN.mp3), the name is the recording it is made from and what the
 * console shows. tools/make_sd_card.py reads this list to prepare the card. */
#define PROMPT_EXECUTING "0001_executing"
#define PROMPT_ENTER_NUMBER "0002_enter_number"
#define PROMPT_DO_YOU_CONFIRM "0003_do_you_confirm"
#define PROMPT_CANCELED "0004_canceled"
#define PROMPT_PROGRAMMING_TV "0005_programming_tv"
#define PROMPT_PROGRAMMING_DONE "0006_programming_done"
/* Played instead of "Executing" if a needed IR code has not been learned yet */
#define PROMPT_NOT_PROGRAMMED "0007_not_programmed"
/* "Save logs" (section 12): at once, then when the logs are on the flash */
#define PROMPT_SAVING_LOGS "0008_saving_logs"
#define PROMPT_LOGS_SAVED "0009_logs_saved"
#define PROMPT_LOGS_SAVE_ERROR "0010_logs_save_error"
/* "Help!": everything stopped */
#define PROMPT_ALL_STOPPED "0026_all_stopped"

/* Wizard prompts, in wizard order: Power, CH+, CH-, 0..9, VOL+, VOL- */
#define PROMPT_IR_BUTTONS {    \
    "0011_press_power",        \
    "0012_press_channel_up",   \
    "0013_press_channel_down", \
    "0014_press_0",            \
    "0015_press_1",            \
    "0016_press_2",            \
    "0017_press_3",            \
    "0018_press_4",            \
    "0019_press_5",            \
    "0020_press_6",            \
    "0021_press_7",            \
    "0022_press_8",            \
    "0023_press_9",            \
    "0024_press_volume_up",    \
    "0025_press_volume_down",  \
}

/* Self-test announcements (played before / after each test) */
#define PROMPT_TEST_AUDIO_PLAYER "0031_test_audio_player"
#define PROMPT_TEST_VOICE_MODULE "0032_test_voice_module"
#define PROMPT_TEST_IR_LOOPBACK "0033_test_infrared"
#define PROMPT_TEST_IR_CODES "0034_test_ir_codes"
#define PROMPT_TEST_BED_OUTPUTS "0035_test_bed_outputs"
#define PROMPT_TEST_OK "0036_test_ok"
#define PROMPT_TEST_WARNING "0037_test_warning"
#define PROMPT_TEST_FAILED "0038_test_failed"
#define PROMPT_TEST_ALL_PASSED "0039_test_all_passed"
#define PROMPT_TEST_SOME_FAILED "0040_test_some_failed"

/* Test sounds (the DFPlayer can only play files, not generate tones) */
#define PROMPT_BEEP "0041_beep"
#define PROMPT_CHIME "0042_chime"
/* Self-test: "checked another 10 prompt files" during the silent file check */
#define PROMPT_TEST_PROGRESS "0043_test_progress"

/* Peripheral failures (section 11) */
#define PROMPT_FAIL_VOICE_MODULE "0051_fail_voice_module"
#define PROMPT_FAIL_INFRARED "0052_fail_infrared"
#define PROMPT_FAIL_BUTTON "0053_fail_button"

/* Short beep at boot to check player + speaker (0 = off) */
#define BOOT_BEEP_ENABLE 1

/* =========================================================================
 *  9. DIAGNOSTICS / CONSOLE
 * ========================================================================= */
/* Periodic one-line status in the console (0 = off) */
#define STATUS_LOG_INTERVAL_MS 60000
/* IR loopback test (at boot and in the self-test): the LED sends test frames
 * that the receiver (mounted so it sees the LED) must capture correctly.
 * Each pulse may differ by the tolerance (TSOP4838 itself shifts pulse
 * edges by up to ~160 us). */
#define IR_LOOPBACK_TEST_AT_BOOT 1
#define IR_LOOPBACK_FRAMES 3
#define IR_LOOPBACK_GAP_MS 60
#define IR_LOOPBACK_TOLERANCE_US 250

/* =========================================================================
 * 10. SELF-TEST  (long button press)
 * ========================================================================= */
/* Try every prompt file silently (about 0.7 s each) and list missing ones. */
#define SELFTEST_CHECK_ALL_PROMPTS 1
/* Play PROMPT_TEST_PROGRESS after every this many checked files (0 = never). */
#define SELFTEST_PROGRESS_EVERY 10
/* Solenoid test: energise each output briefly so it clicks once.
 * WARNING: the bed may twitch. 0 = skip this test. */
#define SELFTEST_PULSE_SOLENOIDS 1
#define SELFTEST_SOLENOID_PULSE_MS 150
#define SELFTEST_SOLENOID_GAP_MS 800

/* =========================================================================
 * 11. PERIPHERAL FAILURE MESSAGES
 * =========================================================================
 * A failure that makes a peripheral unusable is announced once, as soon as no
 * dialog is in progress, without any self-test. Every failure is also logged. */
#define FAULT_ANNOUNCE_ENABLE 1
/* Working again for this long = repaired (a later failure is a new one). */
#define FAULT_CLEAR_MS 5000
/* Minimum time between two announcements of the same failure, so that a loose
 * wire does not make the device talk all the time. */
#define FAULT_MIN_INTERVAL_MS (10 * 60 * 1000)
/* If the message could not be played: try again after this time ... */
#define FAULT_RETRY_MS 60000
/* ... at most this many times in total. */
#define FAULT_MAX_ATTEMPTS 3

/* =========================================================================
 * 12. LOG SAVING  (voice command "Save logs")
 * =========================================================================
 * The latest console lines are kept in RAM. "Save logs" writes them to the
 * "logs" flash partition (partitions.csv), together with the lines logged
 * during the next LOG_SAVE_AFTER_MS. Each save is one file ("batch"), see
 * logstore.h for the format. */
#define LOG_RAM_LINES 200
#define LOG_SAVE_AFTER_MS 5000
/* Room for lines logged while a save is in progress (at most this many of
 * them are saved). RAM used: (LOG_RAM_LINES + this) * (LOG_LINE_MAX + 4). */
#define LOG_SAVE_EXTRA_LINES 100
/* Longer lines are cut. */
#define LOG_LINE_MAX 192
/* At most this many batches are kept; the oldest are deleted first (also
 * when the partition is full). */
#define LOG_FLASH_MAX_BATCHES 50
#define LOG_PARTITION_LABEL "logs"

/* =========================================================================
 * 13. WiFi ACCESS POINT + WEB PAGE
 * =========================================================================
 * Connect a phone to this WiFi and open http://192.168.4.1 : saved log
 * batches and a live console. Opening the page also sets the ESP32's clock
 * from the phone, so later batches are named by date. */
#define WEB_ENABLE 1
#define WIFI_AP_SSID "SterowanieMowa"
/* At least 8 characters; "" = open network (anyone nearby can read the logs) */
#define WIFI_AP_PASSWORD "zmien-to-haslo"
#define WIFI_AP_CHANNEL 6
#define WIFI_AP_MAX_CONN 2
/* Lower WiFi transmit power in 0.25 dBm (e.g. 44 = 11 dBm) if the radio
 * disturbs the audio or the supply; leave undefined for the default. */
/* #define WIFI_AP_MAX_TX_POWER_QDBM 44 */
/* Live console: poll interval, lines per answer, lines kept in the browser */
#define WEB_LIVE_POLL_MS 1000
#define WEB_LIVE_MAX_LINES 100
#define WEB_CONSOLE_MAX_LINES 500

/* After the 15th button: 0 = go to sleep, 1 = stay in LISTENING_COMMAND */
#define WIZARD_DONE_STAY_LISTENING 0
