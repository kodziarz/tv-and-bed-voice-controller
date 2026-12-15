/*
 * voice_sm.c - voice control state machine (see state-machine.txt).
 *
 *   ASLEEP --wake word--> LISTENING_COMMAND
 *   LISTENING_COMMAND --immediate--> (IR) LISTENING_COMMAND
 *                     --compound--> ENTERING_NUMBER
 *                     --"Remote programming"--> PROGRAMMING_IR
 *                     --15 s wake window over--> ASLEEP
 *   ENTERING_NUMBER --"Confirm"--> execute, LISTENING_COMMAND
 *                   --silence after digits--> AWAITING_CONFIRMATION
 *                   --silence, no digits--> "Canceled", ASLEEP
 *   AWAITING_CONFIRMATION --"Confirm"--> execute, LISTENING_COMMAND
 *                         --digit--> ENTERING_NUMBER
 *                         --2nd unanswered prompt--> "Canceled", ASLEEP
 *   PROGRAMMING_IR --15 buttons learned--> ASLEEP (or LISTENING_COMMAND)
 *                  --timeout--> "Canceled", ASLEEP
 *   any --"Cancel"--> stop outputs, "Canceled", ASLEEP
 *
 * All prompts are played from this task and block it, so nothing the
 * module recognises during playback is processed (echo guard).
 */
#include "voice_sm.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "app_config.h"
#include "audio.h"
#include "bed.h"
#include "button.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "fault.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "ir.h"
#include "logstore.h"
#include "nvs.h"
#include "selftest.h"
#include "sen0539.h"
#include "tv_actions.h"

static const char *TAG = "voice_sm";

typedef enum {
    ST_ASLEEP,
    ST_LISTENING_COMMAND,
    ST_ENTERING_NUMBER,
    ST_AWAITING_CONFIRMATION,
    ST_PROGRAMMING_IR,
} sm_state_t;

static const char *const k_state_names[] = {
    "ASLEEP", "LISTENING_COMMAND", "ENTERING_NUMBER", "AWAITING_CONFIRMATION", "PROGRAMMING_IR",
};

typedef enum {
    CMD_NONE,
    CMD_WAKE,
    CMD_DIGIT,
    /* immediate */
    CMD_TURN_ON_TV,
    CMD_CHANNEL_UP,
    CMD_CHANNEL_DOWN,
    /* compound */
    CMD_BED_UP,
    CMD_BED_DOWN,
    CMD_BACK_UP,
    CMD_BACK_DOWN,
    CMD_CHANGE_CHANNEL,
    CMD_VOLUME_UP,
    CMD_VOLUME_DOWN,
    /* control */
    CMD_CONFIRM,
    CMD_CANCEL,
    CMD_PROGRAM_REMOTE,
    CMD_SAVE_LOGS,
    CMD_HELP,
    CMD_SET_MODULE_VOLUME,  /* compound */
    CMD_COUNT,
} cmd_t;

static const char *const k_cmd_names[] = {
    "?", "<wake word>", "<digit>", "Turn on TV", "Channel up", "Channel down",
    "Bed up", "Bed down", "Back up", "Back down", "Change channel to",
    "Increase volume by", "Decrease volume by", "Confirm", "Cancel", "Remote programming",
    "Save logs", "Help!", "Set module volume",
};
_Static_assert(sizeof(k_cmd_names) / sizeof(k_cmd_names[0]) == CMD_COUNT, "k_cmd_names");

typedef struct {
    const char *name;
    uint8_t max_digits;
    int min;
    int max;
    bool zero_cancels;
} compound_spec_t;

#define MAX_DIGITS_ANY 3

static const char *const k_ir_prompts[IR_BTN_COUNT] = PROMPT_IR_BUTTONS;

static struct {
    sm_state_t state;
    bool forced_sleep;            /* ASLEEP because of Cancel / abort       */
    int64_t awake_deadline_ms;    /* software mirror of the module's window */
    int64_t timer_ref_ms;         /* start of the current silence timeout   */
    cmd_t pending;                /* compound command waiting for a number  */
    uint8_t digits[MAX_DIGITS_ANY];
    uint8_t digit_count;
    uint8_t prompt_counter;
    int wizard_index;
} s;

static QueueHandle_t s_button_q;
static ir_code_t s_learned;       /* large, keep off the stack */
static int64_t s_wizard_last_reminder_ms;
static int64_t s_last_status_ms;

/* ---- command log: everything a recognised word causes is collected here
 * and printed as one "COMMAND ... => ..." line. */
static char s_actions[640];
static size_t s_actions_len;
static bool s_recording;

/* What the state-machine task is blocked on (for the stall watchdog). */
static const char *volatile s_busy = "idle";
static volatile bool s_in_selftest;

static void act(const char *fmt, ...)
{
    if (!s_recording || s_actions_len >= sizeof(s_actions) - 1) {
        return;
    }
    if (s_actions_len > 0) {
        s_actions_len += snprintf(s_actions + s_actions_len, sizeof(s_actions) - s_actions_len, "; ");
    }
    if (s_actions_len < sizeof(s_actions) - 1) {
        va_list ap;
        va_start(ap, fmt);
        s_actions_len += vsnprintf(s_actions + s_actions_len, sizeof(s_actions) - s_actions_len, fmt, ap);
        va_end(ap);
    }
    if (s_actions_len > sizeof(s_actions) - 1) {
        s_actions_len = sizeof(s_actions) - 1;
    }
}



/* ------------------------------------------------------------ helpers -- */

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void restart_timer(void)
{
    s.timer_ref_ms = now_ms();
}

static int64_t elapsed_ms(void)
{
    return now_ms() - s.timer_ref_ms;
}

static const compound_spec_t *compound_spec(cmd_t c);
static int number_value(void);

/* One line describing what the state machine is doing right now. */
static void log_context(void)
{
    int64_t t = now_ms();
    switch (s.state) {
    case ST_ASLEEP:
        ESP_LOGI(TAG, "  [ASLEEP] waiting for the wake word%s",
                 s.forced_sleep ? "" : " (late commands still accepted)");
        break;
    case ST_LISTENING_COMMAND:
        ESP_LOGI(TAG, "  [LISTENING] say a command; wake window ends in %.1f s",
                 (s.awake_deadline_ms - t) / 1000.0);
        break;
    case ST_ENTERING_NUMBER: {
        const compound_spec_t *sp = compound_spec(s.pending);
        if (s.digit_count == 0) {
            ESP_LOGI(TAG, "  [NUMBER] \"%s\": no digits yet (max %u, range %d..%d); cancel in %.1f s",
                     sp->name, sp->max_digits, sp->min, sp->max,
                     (TIMEOUT_NO_DIGIT_MS - elapsed_ms()) / 1000.0);
        } else {
            ESP_LOGI(TAG, "  [NUMBER] \"%s\": %d (%u/%u digits); say Confirm, or \"Do you confirm?\" in %.1f s",
                     sp->name, number_value(), s.digit_count, sp->max_digits,
                     (TIMEOUT_DIGIT_SILENCE_MS - elapsed_ms()) / 1000.0);
        }
        break;
    }
    case ST_AWAITING_CONFIRMATION:
        ESP_LOGI(TAG, "  [CONFIRM?] \"%s %d\": prompt %u/%d, waiting %.1f s",
                 compound_spec(s.pending)->name, number_value(), s.prompt_counter,
                 CONFIRMATION_MAX_PROMPTS, (TIMEOUT_CONFIRMATION_MS - elapsed_ms()) / 1000.0);
        break;
    case ST_PROGRAMMING_IR:
        ESP_LOGI(TAG, "  [PROGRAMMING] step %d/%d: button %s", s.wizard_index + 1, IR_BTN_COUNT,
                 ir_button_name(s.wizard_index));
        break;
    }
}

static void set_state(sm_state_t st)
{
    if (st != s.state) {
        ESP_LOGI(TAG, "STATE %s -> %s", k_state_names[s.state], k_state_names[st]);
        act("state %s -> %s", k_state_names[s.state], k_state_names[st]);
        s.state = st;
    }
}

/* Play a prompt, then apply the echo guard. */
static bool say(const char *prompt)
{
    ESP_LOGD(TAG, "prompt %s (voice input ignored while playing)", prompt);
    s_busy = prompt;
    bool ok = audio_play(prompt);
    s_busy = "echo guard";
    act("play %s%s", prompt, ok ? "" : " (FAILED)");
    vTaskDelay(pdMS_TO_TICKS(ECHO_GUARD_MS));
    sen0539_flush();
    s_busy = "idle";
    return ok;
}

static const compound_spec_t *compound_spec(cmd_t c)
{
    static const compound_spec_t bed_up = { "Bed up", LIMIT_BED_MAX_DIGITS, LIMIT_BED_MIN_S, LIMIT_BED_MAX_S, ZERO_CANCELS_BED };
    static const compound_spec_t bed_dn = { "Bed down", LIMIT_BED_MAX_DIGITS, LIMIT_BED_MIN_S, LIMIT_BED_MAX_S, ZERO_CANCELS_BED };
    static const compound_spec_t back_up = { "Back up", LIMIT_BACK_MAX_DIGITS, LIMIT_BACK_MIN_S, LIMIT_BACK_MAX_S, ZERO_CANCELS_BACK };
    static const compound_spec_t back_dn = { "Back down", LIMIT_BACK_MAX_DIGITS, LIMIT_BACK_MIN_S, LIMIT_BACK_MAX_S, ZERO_CANCELS_BACK };
    static const compound_spec_t chan = { "Change channel to", LIMIT_CHANNEL_MAX_DIGITS, LIMIT_CHANNEL_MIN, LIMIT_CHANNEL_MAX, false };
    static const compound_spec_t vol_up = { "Increase volume by", LIMIT_VOLUME_MAX_DIGITS, LIMIT_VOLUME_MIN_STEPS, LIMIT_VOLUME_MAX_STEPS, ZERO_CANCELS_VOLUME };
    static const compound_spec_t vol_dn = { "Decrease volume by", LIMIT_VOLUME_MAX_DIGITS, LIMIT_VOLUME_MIN_STEPS, LIMIT_VOLUME_MAX_STEPS, ZERO_CANCELS_VOLUME };
    static const compound_spec_t mod_vol = { "Set module volume", LIMIT_MODULE_VOLUME_MAX_DIGITS, LIMIT_MODULE_VOLUME_MIN, LIMIT_MODULE_VOLUME_MAX, ZERO_CANCELS_MODULE_VOLUME };
    _Static_assert(LIMIT_BED_MAX_DIGITS <= MAX_DIGITS_ANY && LIMIT_BACK_MAX_DIGITS <= MAX_DIGITS_ANY &&
                   LIMIT_CHANNEL_MAX_DIGITS <= MAX_DIGITS_ANY && LIMIT_VOLUME_MAX_DIGITS <= MAX_DIGITS_ANY &&
                   LIMIT_MODULE_VOLUME_MAX_DIGITS <= MAX_DIGITS_ANY,
                   "increase MAX_DIGITS_ANY");
    switch (c) {
    case CMD_BED_UP:         return &bed_up;
    case CMD_BED_DOWN:       return &bed_dn;
    case CMD_BACK_UP:        return &back_up;
    case CMD_BACK_DOWN:      return &back_dn;
    case CMD_CHANGE_CHANNEL: return &chan;
    case CMD_VOLUME_UP:      return &vol_up;
    case CMD_VOLUME_DOWN:    return &vol_dn;
    case CMD_SET_MODULE_VOLUME: return &mod_vol;
    default:                 return NULL;
    }
}

static cmd_t classify(uint8_t id, uint8_t *digit)
{
    if (id >= SEN_ID_DIGIT_ZERO && id <= SEN_ID_DIGIT_ZERO + 9) {
        *digit = id - SEN_ID_DIGIT_ZERO;
        return CMD_DIGIT;
    }
    /* A duplicate ID in app_config.h is a compile error here. */
    switch (id) {
    case SEN_ID_WAKE_DEFAULT:
    case SEN_ID_WAKE_LEARNED:     return CMD_WAKE;
    case SEN_ID_TURN_ON_TV:       return CMD_TURN_ON_TV;
    case SEN_ID_CHANNEL_UP:       return CMD_CHANNEL_UP;
    case SEN_ID_CHANNEL_DOWN:     return CMD_CHANNEL_DOWN;
    case SEN_ID_BED_UP:           return CMD_BED_UP;
    case SEN_ID_BED_DOWN:         return CMD_BED_DOWN;
    case SEN_ID_BACK_UP:          return CMD_BACK_UP;
    case SEN_ID_BACK_DOWN:        return CMD_BACK_DOWN;
    case SEN_ID_CHANGE_CHANNEL:   return CMD_CHANGE_CHANNEL;
    case SEN_ID_VOLUME_UP_BY:     return CMD_VOLUME_UP;
    case SEN_ID_VOLUME_DOWN_BY:   return CMD_VOLUME_DOWN;
    case SEN_ID_CONFIRM:          return CMD_CONFIRM;
    case SEN_ID_CANCEL:           return CMD_CANCEL;
    case SEN_ID_PROGRAM_REMOTE:   return CMD_PROGRAM_REMOTE;
    case SEN_ID_SAVE_LOGS:        return CMD_SAVE_LOGS;
    case SEN_ID_HELP:             return CMD_HELP;
    case SEN_ID_SET_MODULE_VOLUME: return CMD_SET_MODULE_VOLUME;
    default:                      return CMD_NONE;
    }
}

static void clear_number(void)
{
    s.pending = CMD_NONE;
    s.digit_count = 0;
    s.prompt_counter = 0;
}

static int number_value(void)
{
    int v = 0;
    for (int i = 0; i < s.digit_count; i++) {
        v = v * 10 + s.digits[i];
    }
    return v;
}

/* ---------------------------------------------------------- sleeping -- */

/* "Canceled" + forced sleep. stop_outputs: also halt bed and IR sequences
 * (explicit Cancel / button), not done for timeouts. */
static void cancel_to_sleep(bool stop_outputs)
{
    ESP_LOGI(TAG, "CANCEL from %s%s -> \"Canceled\", forcing module to sleep",
             k_state_names[s.state], stop_outputs ? " (stopping bed + IR)" : "");
    if (stop_outputs) {
        bed_stop_all();
        tv_actions_abort();
        act("stop all bed outputs and IR sequences");
    }
    if (s.state == ST_PROGRAMMING_IR) {
        act("abort remote programming at step %d/%d", s.wizard_index + 1, IR_BTN_COUNT);
    }
    ir_learn_disarm();
    clear_number();
    say(PROMPT_CANCELED);
    s_busy = "forcing voice module to sleep";
    sen0539_force_sleep();
    s_busy = "idle";
    act("force voice module to sleep");
    s.forced_sleep = true;
    set_state(ST_ASLEEP);
    log_context();
}

static void natural_sleep(void)
{
    ir_learn_disarm();
    clear_number();
    s.forced_sleep = false;
    set_state(ST_ASLEEP);
    log_context();
}

/* --------------------------------------------------------- execution -- */

static ir_button_t immediate_button(cmd_t c)
{
    switch (c) {
    case CMD_TURN_ON_TV:   return IR_BTN_POWER;
    case CMD_CHANNEL_UP:   return IR_BTN_CH_UP;
    default:               return IR_BTN_CH_DOWN;
    }
}

static void execute_immediate(cmd_t c)
{
    ir_button_t btn = immediate_button(c);
    if (!ir_is_programmed(btn)) {
        ESP_LOGW(TAG, "EXECUTE \"%s\": IR button %s not programmed - say \"Remote programming\"",
                 k_cmd_names[c], ir_button_name(btn));
        act("NOT executed: IR %s not programmed", ir_button_name(btn));
        say(PROMPT_NOT_PROGRAMMED);
        log_context();
        return;
    }
    ESP_LOGI(TAG, "EXECUTE \"%s\" -> IR %s", k_cmd_names[c], ir_button_name(btn));
    say(PROMPT_EXECUTING);
    act("send IR %s%s", ir_button_name(btn), tv_send_button(btn) ? "" : " (queue full - DROPPED)");
    log_context();
}

/* "Set module volume": voice module + DFPlayer, kept in NVS for the next boot. */
static void set_module_volume(int percent)
{
    bool voice_ok = sen0539_set_volume_percent(percent) == ESP_OK;
    audio_set_volume_percent(percent);
    nvs_handle_t h;
    bool saved = nvs_open(VOLUME_NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK;
    if (saved) {
        saved = nvs_set_u8(h, VOLUME_NVS_KEY, (uint8_t)percent) == ESP_OK && nvs_commit(h) == ESP_OK;
        nvs_close(h);
    }
    act("volume %d%%: voice module %s, DFPlayer set, %s", percent,
        voice_ok ? "set" : "NOT set (offline - applied when it answers)",
        saved ? "kept for the next boot" : "NOT saved in NVS");
}

/* "Help!": stop everything at once - bed outputs first, talk afterwards. */
static void emergency_stop(void)
{
    bed_stop_all();
    tv_actions_abort();
    ir_learn_disarm();
    ESP_LOGW(TAG, "HELP! all bed outputs OFF, IR sequences stopped, dialog %s aborted", k_state_names[s.state]);
    act("EMERGENCY STOP: all bed outputs OFF, IR sequences aborted");
    if (s.state == ST_PROGRAMMING_IR) {
        act("abort remote programming at step %d/%d", s.wizard_index + 1, IR_BTN_COUNT);
    }
    clear_number();
    say(PROMPT_ALL_STOPPED);
    /* The module heard a word, so it is awake: the next command needs no wake word. */
    s.forced_sleep = false;
    set_state(ST_LISTENING_COMMAND);
    log_context();
}

/* "Save logs": answer at once; "Logs saved" / error follows when written. */
static void execute_save_logs(void)
{
    if (logstore_save_start()) {
        ESP_LOGI(TAG, "EXECUTE \"Save logs\" -> saving the latest %d lines + the next %d ms", LOG_RAM_LINES,
                 LOG_SAVE_AFTER_MS);
        say(PROMPT_SAVING_LOGS);
        act("log save started (%d lines + next %d ms)", LOG_RAM_LINES, LOG_SAVE_AFTER_MS);
    } else if (logstore_busy()) {
        ESP_LOGI(TAG, "\"Save logs\": a save is already in progress");
        say(PROMPT_SAVING_LOGS);
        act("save already in progress");
    } else {
        say(PROMPT_LOGS_SAVE_ERROR);
        act("log save NOT possible (see logstore)");
    }
    log_context();
}

static void execute_compound(void)
{
    const compound_spec_t *sp = compound_spec(s.pending);
    int raw = number_value();

    if (raw == 0 && sp->zero_cancels) {
        ESP_LOGI(TAG, "%s 0 -> treated as cancel", sp->name);
        act("value 0 -> cancel");
        cancel_to_sleep(false);
        return;
    }
    int v = raw < sp->min ? sp->min : (raw > sp->max ? sp->max : raw);
    if (v != raw) {
        ESP_LOGW(TAG, "%s %d clamped to %d", sp->name, raw, v);
        act("value %d clamped to %d (limits %d..%d)", raw, v, sp->min, sp->max);
    }
    ESP_LOGI(TAG, "EXECUTE \"%s %d\"", sp->name, v);

    bool ir_ok = true;
    switch (s.pending) {
    case CMD_CHANGE_CHANNEL: ir_ok = tv_channel_programmed(v); break;
    case CMD_VOLUME_UP:      ir_ok = ir_is_programmed(IR_BTN_VOL_UP); break;
    case CMD_VOLUME_DOWN:    ir_ok = ir_is_programmed(IR_BTN_VOL_DOWN); break;
    default: break;
    }

    if (s.pending == CMD_SET_MODULE_VOLUME) {
        /* Set first, so that "Executing" is heard at the new volume. */
        set_module_volume(v);
        say(PROMPT_EXECUTING);
    } else if (!ir_ok) {
        ESP_LOGW(TAG, "needed IR buttons are not programmed - say \"Remote programming\"");
        act("NOT executed: needed IR buttons not programmed");
        say(PROMPT_NOT_PROGRAMMED);
    } else {
        say(PROMPT_EXECUTING);
        bool queued = true;
        switch (s.pending) {
        case CMD_BED_UP:
        case CMD_BED_DOWN:
        case CMD_BACK_UP:
        case CMD_BACK_DOWN: {
            bed_axis_t axis = (s.pending == CMD_BED_UP || s.pending == CMD_BED_DOWN) ? BED_AXIS_BED : BED_AXIS_BACK;
            bed_dir_t dir = (s.pending == CMD_BED_UP || s.pending == CMD_BACK_UP) ? BED_DIR_UP : BED_DIR_DOWN;
            bed_move(axis, dir, v);
            act("%s output ON for %d s", bed_output_name(axis, dir), v);
            break;
        }
        case CMD_CHANGE_CHANNEL:
            queued = tv_send_channel(v);
            act("send IR digits for channel %d (%d ms apart)", v, CHANNEL_DIGIT_DELAY_MS);
            break;
        case CMD_VOLUME_UP:
            queued = tv_send_repeated(IR_BTN_VOL_UP, v, VOLUME_STEP_DELAY_MS);
            act("send IR VOL+ x%d (%d ms apart)", v, VOLUME_STEP_DELAY_MS);
            break;
        case CMD_VOLUME_DOWN:
            queued = tv_send_repeated(IR_BTN_VOL_DOWN, v, VOLUME_STEP_DELAY_MS);
            act("send IR VOL- x%d (%d ms apart)", v, VOLUME_STEP_DELAY_MS);
            break;
        default:
            break;
        }
        if (!queued) {
            act("IR queue full - DROPPED");
        }
    }
    clear_number();
    /* Module stays awake for its default window after the last word. */
    set_state(ST_LISTENING_COMMAND);
    log_context();
}

static void start_compound(cmd_t c)
{
    clear_number();
    s.pending = c;
    const compound_spec_t *sp = compound_spec(c);
    act("expect number: up to %u digits, %d..%d", sp->max_digits, sp->min, sp->max);
    say(PROMPT_ENTER_NUMBER);
    set_state(ST_ENTERING_NUMBER);
    restart_timer();
    log_context();
}

/* Returns true if the digit was accepted. */
static bool append_digit(uint8_t d)
{
    const compound_spec_t *sp = compound_spec(s.pending);
    if (s.digit_count >= sp->max_digits) {
        ESP_LOGW(TAG, "digit %u ignored: \"%s\" takes at most %u digits", d, sp->name, sp->max_digits);
        act("digit ignored (max %u digits)", sp->max_digits);
        return false;
    }
    s.digits[s.digit_count++] = d;
    act("number is now %d (%u/%u digits)", number_value(), s.digit_count, sp->max_digits);
    return true;
}

/* ------------------------------------------------------------ wizard -- */

#define WIZ_TAG "wizard"
#define WIZARD_REMINDER_MS 3000

static void wizard_prompt_current(void)
{
    ir_learn_disarm();            /* nothing captured while we speak */
    ESP_LOGI(WIZ_TAG, "[%2d/%d] ---- button %s ----", s.wizard_index + 1, IR_BTN_COUNT,
             ir_button_name(s.wizard_index));
    ESP_LOGI(WIZ_TAG, "[%2d/%d] playing prompt %s", s.wizard_index + 1, IR_BTN_COUNT,
             k_ir_prompts[s.wizard_index]);
    say(k_ir_prompts[s.wizard_index]);
    ir_learn_stats(NULL, NULL, true);
    ir_learn_arm();
    restart_timer();
    s_wizard_last_reminder_ms = now_ms();
    ESP_LOGI(WIZ_TAG, "[%2d/%d] receiver ON - press %s on the TV remote (aim at the receiver), "
             "waiting up to %d s", s.wizard_index + 1, IR_BTN_COUNT, ir_button_name(s.wizard_index),
             TIMEOUT_IR_LEARN_MS / 1000);
}

static void wizard_start(void)
{
    tv_actions_abort();
    clear_number();
    ESP_LOGI(WIZ_TAG, "======== REMOTE PROGRAMMING START (%d buttons) ========", IR_BTN_COUNT);
    act("start remote programming (%d buttons)", IR_BTN_COUNT);
    ESP_LOGI(WIZ_TAG, "order: POWER, CH+, CH-, 0..9, VOL+, VOL-; abort with \"Cancel\" or a short button press");
    say(PROMPT_PROGRAMMING_TV);
    s.wizard_index = 0;
    set_state(ST_PROGRAMMING_IR);
    wizard_prompt_current();
}

static void wizard_poll(void)
{
    const int step = s.wizard_index + 1;
    if (ir_learn_take(&s_learned)) {
        ir_learn_disarm();
        uint32_t seen, rejected;
        ir_learn_stats(&seen, &rejected, false);
        ESP_LOGI(WIZ_TAG, "[%2d/%d] %s captured after %.1f s (%lu frame(s) received, %lu rejected)",
                 step, IR_BTN_COUNT, ir_button_name(s.wizard_index), elapsed_ms() / 1000.0,
                 (unsigned long)seen, (unsigned long)rejected);
        if (ir_store_code(s.wizard_index, &s_learned) != ESP_OK) {
            ESP_LOGE(WIZ_TAG, "[%2d/%d] saving to NVS FAILED - aborting programming", step, IR_BTN_COUNT);
            cancel_to_sleep(false);
            return;
        }
        s.wizard_index++;
        if (s.wizard_index < IR_BTN_COUNT) {
            wizard_prompt_current();
            return;
        }
        ESP_LOGI(WIZ_TAG, "======== REMOTE PROGRAMMING COMPLETE ========");
        ir_log_table();
        say(PROMPT_PROGRAMMING_DONE);
#if WIZARD_DONE_STAY_LISTENING
        s.awake_deadline_ms = now_ms() + SEN0539_WAKE_TIME_S * 1000;
        set_state(ST_LISTENING_COMMAND);
        log_context();
#else
        natural_sleep();
#endif
    } else if (elapsed_ms() >= TIMEOUT_IR_LEARN_MS) {
        uint32_t seen, rejected;
        ir_learn_stats(&seen, &rejected, false);
        ESP_LOGW(WIZ_TAG, "[%2d/%d] TIMEOUT: no valid signal for %s within %d s (%lu frame(s) received, "
                 "%lu rejected)", step, IR_BTN_COUNT, ir_button_name(s.wizard_index),
                 TIMEOUT_IR_LEARN_MS / 1000, (unsigned long)seen, (unsigned long)rejected);
        if (seen == 0) {
            ESP_LOGW(WIZ_TAG, "nothing at all reached the receiver: check remote batteries, aim, "
                     "TSOP4838 wiring (OUT -> GPIO%d)", PIN_IR_RX);
        }
        if (s.wizard_index == 0) {
            ESP_LOGW(WIZ_TAG, "programming aborted; no button was changed");
        } else {
            ESP_LOGW(WIZ_TAG, "programming aborted; steps 1..%d were saved, %d..%d keep their old codes",
                     s.wizard_index, step, IR_BTN_COUNT);
        }
        cancel_to_sleep(false);
    } else if (now_ms() - s_wizard_last_reminder_ms >= WIZARD_REMINDER_MS) {
        s_wizard_last_reminder_ms = now_ms();
        ESP_LOGI(WIZ_TAG, "[%2d/%d] still waiting for %s ... %.0f s left", step, IR_BTN_COUNT,
                 ir_button_name(s.wizard_index), (TIMEOUT_IR_LEARN_MS - elapsed_ms()) / 1000.0);
    }
}

/* ---------------------------------------------------- event handling -- */

static void handle_voice_inner(uint8_t id)
{
    uint8_t digit = 0;
    cmd_t c = classify(id, &digit);
    if (c == CMD_NONE) {
        ESP_LOGI(TAG, "HEARD id %u - not used by this program (state %s)", id, k_state_names[s.state]);
        act("ignored: id not assigned to any command");
        return;
    }
    if (c == CMD_DIGIT) {
        ESP_LOGI(TAG, "HEARD digit %u (id %u) in %s", digit, id, k_state_names[s.state]);
    } else {
        ESP_LOGI(TAG, "HEARD \"%s\" (id %u) in %s", k_cmd_names[c], id, k_state_names[s.state]);
    }

    /* Any recognised word restarts the module's wake window. */
    s.awake_deadline_ms = now_ms() + SEN0539_WAKE_TIME_S * 1000;

    /* Highest priority, in every state (also "asleep" if the module heard it). */
    if (c == CMD_HELP) {
        emergency_stop();
        return;
    }

    if (c == CMD_WAKE) {
        act("wake window (re)started: %d s", SEN0539_WAKE_TIME_S);
        if (s.state == ST_ASLEEP) {
            s.forced_sleep = false;
            set_state(ST_LISTENING_COMMAND);
        }
        log_context();
        return;
    }

    if (s.state == ST_ASLEEP) {
        if (s.forced_sleep || !ASLEEP_ACCEPT_CMDS_AFTER_TIMEOUT) {
            ESP_LOGI(TAG, "  ignored: asleep, say the wake word first");
            act("ignored: asleep, wake word needed first");
            return;
        }
        ESP_LOGI(TAG, "  module is still awake - resuming LISTENING_COMMAND");
        set_state(ST_LISTENING_COMMAND);
    }

    /* Priority abort, valid in every active state. */
    if (c == CMD_CANCEL) {
        cancel_to_sleep(true);
        return;
    }

    bool used = true;
    switch (s.state) {
    case ST_LISTENING_COMMAND:
        if (c == CMD_TURN_ON_TV || c == CMD_CHANNEL_UP || c == CMD_CHANNEL_DOWN) {
            execute_immediate(c);
        } else if (compound_spec(c)) {
            start_compound(c);
        } else if (c == CMD_PROGRAM_REMOTE) {
            wizard_start();
        } else if (c == CMD_SAVE_LOGS) {
            execute_save_logs();
        } else {
            used = false;
        }
        break;

    case ST_ENTERING_NUMBER:
        if (c == CMD_DIGIT) {
            if (append_digit(digit)) {
                restart_timer();
                act("silence timer restarted (%.1f s)", TIMEOUT_DIGIT_SILENCE_MS / 1000.0);
                log_context();
            }
        } else if (c == CMD_CONFIRM) {
            if (s.digit_count > 0) {
                execute_compound();
            } else {
                ESP_LOGI(TAG, "  Confirm without a number - asking again");
                act("no digits yet - ask for the number again");
                say(PROMPT_ENTER_NUMBER);
                restart_timer();
                log_context();
            }
        } else {
            used = false;
        }
        break;

    case ST_AWAITING_CONFIRMATION:
        if (c == CMD_CONFIRM) {
            execute_compound();
        } else if (c == CMD_DIGIT) {
            if (append_digit(digit)) {
                s.prompt_counter = 0;
                set_state(ST_ENTERING_NUMBER);
                restart_timer();
                log_context();
            }
        } else {
            used = false;
        }
        break;

    case ST_PROGRAMMING_IR:     /* only Cancel (handled above) */
    case ST_ASLEEP:
        used = false;
        break;
    }
    if (!used) {
        ESP_LOGI(TAG, "  ignored: not valid in %s", k_state_names[s.state]);
        act("ignored: not valid in %s", k_state_names[s.state]);
    }
}

static void handle_voice(uint8_t id)
{
    uint8_t digit = 0;
    cmd_t c = classify(id, &digit);
    char what[40];
    if (c == CMD_DIGIT) {
        snprintf(what, sizeof(what), "digit %u", digit);
    } else if (c == CMD_NONE) {
        snprintf(what, sizeof(what), "<unknown>");
    } else {
        snprintf(what, sizeof(what), "%s", k_cmd_names[c]);
    }
    const sm_state_t before = s.state;

    s_actions_len = 0;
    s_actions[0] = '\0';
    s_recording = true;
    handle_voice_inner(id);
    s_recording = false;

    ESP_LOGI("COMMAND", "\"%s\" (id %u) in %s => %s", what, id, k_state_names[before],
             s_actions_len ? s_actions : "no action");
}

static void handle_timeouts(void)
{
    switch (s.state) {
    case ST_LISTENING_COMMAND:
        if (now_ms() >= s.awake_deadline_ms) {
            ESP_LOGI(TAG, "wake window over (%d s without a command) - module went to sleep",
                     SEN0539_WAKE_TIME_S);
            natural_sleep();
        }
        break;

    case ST_ENTERING_NUMBER:
        if (s.digit_count == 0) {
            if (elapsed_ms() >= TIMEOUT_NO_DIGIT_MS) {
                ESP_LOGI(TAG, "TIMEOUT: no digit within %.1f s", TIMEOUT_NO_DIGIT_MS / 1000.0);
                cancel_to_sleep(false);
            }
        } else if (elapsed_ms() >= TIMEOUT_DIGIT_SILENCE_MS) {
            ESP_LOGI(TAG, "TIMEOUT: %.1f s silence after digits -> asking \"Do you confirm?\" (1/%d)",
                     TIMEOUT_DIGIT_SILENCE_MS / 1000.0, CONFIRMATION_MAX_PROMPTS);
            s.prompt_counter = 1;
            say(PROMPT_DO_YOU_CONFIRM);
            set_state(ST_AWAITING_CONFIRMATION);
            restart_timer();
            log_context();
        }
        break;

    case ST_AWAITING_CONFIRMATION:
        if (elapsed_ms() >= TIMEOUT_CONFIRMATION_MS) {
            if (s.prompt_counter < CONFIRMATION_MAX_PROMPTS) {
                s.prompt_counter++;
                ESP_LOGI(TAG, "TIMEOUT: no answer -> asking \"Do you confirm?\" again (%u/%d)",
                         s.prompt_counter, CONFIRMATION_MAX_PROMPTS);
                say(PROMPT_DO_YOU_CONFIRM);
                restart_timer();
                log_context();
            } else {
                ESP_LOGI(TAG, "no confirmation after %d prompts", CONFIRMATION_MAX_PROMPTS);
                cancel_to_sleep(false);
            }
        }
        break;

    case ST_PROGRAMMING_IR:
        wizard_poll();
        break;

    case ST_ASLEEP:
        break;
    }
}

static void log_status(void)
{
    int m = bed_active_mask();
    ESP_LOGI(TAG, "STATUS: %s | voice module %s | DFPlayer %s | bed outputs ON: %s%s%s%s%s",
             k_state_names[s.state], sen0539_is_online() ? "online" : "OFFLINE",
             audio_player_online() ? "online" : "no answer", m ? "" : "none",
             m & 1 ? "bed-up " : "", m & 2 ? "bed-down " : "", m & 4 ? "back-up " : "",
             m & 8 ? "back-down" : "");
    if (s.state != ST_ASLEEP) {
        log_context();
    }
}

/* A short press during the self-test aborts it. */
static bool selftest_should_abort(void)
{
    button_event_t ev;
    return xQueueReceive(s_button_q, &ev, 0) == pdTRUE && ev == BUTTON_SHORT;
}

static void run_selftest(void)
{
    tv_actions_abort();
    ir_learn_disarm();
    clear_number();
    s_in_selftest = true;
    selftest_run(selftest_should_abort);
    s_in_selftest = false;
    /* Whatever the module heard during the test is discarded. */
    sen0539_flush();
    s.forced_sleep = true;
    set_state(ST_ASLEEP);
    log_context();
}

static void handle_button(button_event_t ev)
{
    if (ev == BUTTON_LONG) {
        ESP_LOGI(TAG, "button long press -> SELF-TEST (dialog %s aborted)", k_state_names[s.state]);
        run_selftest();
    } else if (s.state != ST_ASLEEP) {
        ESP_LOGI(TAG, "button press -> cancel");
        cancel_to_sleep(true);
    } else {
        ESP_LOGI(TAG, "button press while asleep: outputs stopped, nothing to cancel");
    }
}

/* -------------------------------------------------------------- task -- */

void voice_sm_button_event(button_event_t ev)
{
    if (s_button_q) {
        xQueueSend(s_button_q, &ev, 0);
    }
}

static void stall_check_cb(void *arg)
{
    int64_t idle = now_ms() - sen0539_last_poll_ms();
    if (!s_in_selftest && sen0539_last_poll_ms() > 0 && idle >= SEN0539_POLL_STALL_WARN_MS) {
        ESP_LOGW(TAG, "voice polling STALLED for %.0f s - commands are not being read. "
                 "State %s, task busy with: %s", idle / 1000.0, k_state_names[s.state], s_busy);
    }
}

/* Announce the end of a log save (not in the middle of a dialog). */
static void handle_log_save(void)
{
    if (s.state != ST_ASLEEP && s.state != ST_LISTENING_COMMAND) {
        return;
    }
    logstore_result_t r = logstore_take_result();
    if (r != LOGSTORE_NONE) {
        ESP_LOGI(TAG, "log save %s", r == LOGSTORE_SAVED ? "finished" : "FAILED");
        say(r == LOGSTORE_SAVED ? PROMPT_LOGS_SAVED : PROMPT_LOGS_SAVE_ERROR);
    }
}

/* Announce a failed peripheral once no dialog is in progress. */
static void handle_faults(void)
{
    bool online = sen0539_is_online();
    fault_set(FAULT_VOICE_MODULE, !online || !sen0539_reads_ok(),
              online ? "answers, but register reads do not work" : "no answer on I2C");

    fault_t f = fault_next();
    if (f != FAULT_COUNT && s.state == ST_ASLEEP) {
        ESP_LOGW(TAG, "announcing peripheral failure: %s", fault_prompt(f));
        fault_spoken(f, say(fault_prompt(f)));
    }
}

static void sm_task(void *arg)
{
    ESP_LOGI(TAG, "poll loop running: reading the voice module every %d ms", SEN0539_POLL_INTERVAL_MS);
    for (;;) {
        button_event_t ev;
        if (xQueueReceive(s_button_q, &ev, pdMS_TO_TICKS(SEN0539_POLL_INTERVAL_MS)) == pdTRUE) {
            handle_button(ev);
        }
        uint8_t id = sen0539_get_cmdid();
        if (id != 0) {
            handle_voice(id);
        }
        handle_timeouts();
        handle_log_save();
        handle_faults();

#if STATUS_LOG_INTERVAL_MS > 0
        if (now_ms() - s_last_status_ms >= STATUS_LOG_INTERVAL_MS) {
            s_last_status_ms = now_ms();
            log_status();
        }
#endif
    }
}

void voice_sm_start(void)
{
    s.state = ST_ASLEEP;
    s.forced_sleep = true;        /* after boot: wait for the wake word */
    s_last_status_ms = now_ms();
    s_button_q = xQueueCreate(4, sizeof(button_event_t));
    xTaskCreate(sm_task, "voice_sm", 6144, NULL, 5, NULL);

    const esp_timer_create_args_t targs = { .callback = stall_check_cb, .name = "poll_watch" };
    esp_timer_handle_t t;
    if (esp_timer_create(&targs, &t) == ESP_OK) {
        esp_timer_start_periodic(t, 5000 * 1000ULL);
    }
    ESP_LOGI(TAG, "voice control running - say the wake word");
}
