/*
 * ir.c - IR learning / storage / transmission. See ir.h.
 */
#include "ir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_config.h"
#include "driver/rmt_rx.h"
#include "driver/rmt_tx.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "ir";

#define RMT_RESOLUTION_HZ   1000000     /* 1 tick = 1 us; durations are in us */
#define RMT_MAX_DURATION    32767
#define TX_TRAILING_SPACE   1000        /* us, idle after the last mark       */

#define NVS_NAMESPACE       "ircodes"
#define BLOB_VERSION        1

/* NEC / Samsung32 timings (us) */
#define NEC_HDR_MARK        9000
#define NEC_HDR_SPACE       4500
#define SAMSUNG_HDR_MARK    4500
#define SAMSUNG_HDR_SPACE   4500
#define PD_BIT_MARK         560
#define PD_ONE_SPACE        1690
#define PD_ZERO_SPACE       560
#define PD_FRAME_PULSES     (2 + 32 * 2 + 1)

typedef struct __attribute__((packed)) {
    uint8_t version;
    uint8_t protocol;
    uint16_t raw_count;
    uint32_t data;
} blob_header_t;

static const char *const k_names[IR_BTN_COUNT] = {
    "POWER", "CH+", "CH-", "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "VOL+", "VOL-",
};

static rmt_channel_handle_t s_tx;
static rmt_channel_handle_t s_rx;
static rmt_encoder_handle_t s_copy_enc;
static QueueHandle_t s_rx_queue;
static SemaphoreHandle_t s_tx_mutex;
static bool s_rx_enabled;

static rmt_symbol_word_t s_rx_buf[IR_RX_MEM_SYMBOLS];
static rmt_symbol_word_t s_tx_buf[IR_RAW_MAX_PULSES / 2 + 1];
static uint16_t s_tx_pulses[IR_RAW_MAX_PULSES];
static ir_code_t s_codes[IR_BTN_COUNT];
static const char *s_reject_reason = "";
static uint32_t s_frames_seen;
static uint32_t s_frames_rejected;

static const rmt_receive_config_t k_rx_cfg = {
    .signal_range_min_ns = 1250,          /* shorter pulses = glitches       */
    .signal_range_max_ns = 12000000,      /* 12 ms of silence ends a frame   */
};

/* ------------------------------------------------------------------ RX -- */

/* In IRAM: with CONFIG_RMT_RX_ISR_CACHE_SAFE it may run while the flash is busy
 * (saving logs). Uses only RAM data and an IRAM FreeRTOS call. */
static bool IRAM_ATTR rx_done_cb(rmt_channel_handle_t ch, const rmt_rx_done_event_data_t *ev, void *ctx)
{
    BaseType_t woken = pdFALSE;
    size_t n = ev->num_symbols;
    xQueueSendFromISR(s_rx_queue, &n, &woken);
    return woken == pdTRUE;
}

static void rx_start_receive(void)
{
    esp_err_t err = rmt_receive(s_rx, s_rx_buf, sizeof(s_rx_buf), &k_rx_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt_receive failed: %s", esp_err_to_name(err));
    }
}

void ir_learn_arm(void)
{
    ESP_LOGD(TAG, "receiver armed (GPIO%d)", PIN_IR_RX);
    xQueueReset(s_rx_queue);
    if (!s_rx_enabled) {
        ESP_ERROR_CHECK(rmt_enable(s_rx));
        s_rx_enabled = true;
    }
    rx_start_receive();
}

void ir_learn_disarm(void)
{
    if (s_rx_enabled) {
        rmt_disable(s_rx);
        s_rx_enabled = false;
    }
    xQueueReset(s_rx_queue);
}

static bool match(uint32_t value, uint32_t target)
{
    uint32_t tol = target * IR_DECODE_TOLERANCE_PCT / 100;
    return value + tol >= target && value <= target + tol;
}

/* Try NEC / Samsung32. Pulses alternate mark/space starting with a mark. */
static bool decode_pulse_distance(const uint16_t *p, size_t n, ir_code_t *out)
{
    if (n != PD_FRAME_PULSES) {
        return false;
    }
    ir_protocol_t proto;
    if (match(p[0], NEC_HDR_MARK) && match(p[1], NEC_HDR_SPACE)) {
        proto = IR_PROTO_NEC;
    } else if (match(p[0], SAMSUNG_HDR_MARK) && match(p[1], SAMSUNG_HDR_SPACE)) {
        proto = IR_PROTO_SAMSUNG;
    } else {
        return false;
    }
    uint32_t data = 0;
    for (int i = 0; i < 32; i++) {
        uint16_t mark = p[2 + 2 * i];
        uint16_t space = p[3 + 2 * i];
        if (!match(mark, PD_BIT_MARK)) {
            return false;
        }
        if (match(space, PD_ONE_SPACE)) {
            data |= (1UL << i);
        } else if (!match(space, PD_ZERO_SPACE)) {
            return false;
        }
    }
    if (!match(p[n - 1], PD_BIT_MARK)) {
        return false;
    }
    out->protocol = proto;
    out->data = data;
    out->raw_count = 0;
    return true;
}

/* Convert received RMT symbols to a mark/space pulse list. */
static bool symbols_to_code(const rmt_symbol_word_t *sym, size_t nsym, ir_code_t *out)
{
    size_t cnt = 0;
    int cur_level = -1;
    uint32_t acc = 0;
    bool overflow = false;

    for (size_t i = 0; i < nsym && !overflow; i++) {
        const uint16_t lv[2] = { sym[i].level0, sym[i].level1 };
        const uint16_t du[2] = { sym[i].duration0, sym[i].duration1 };
        for (int h = 0; h < 2; h++) {
            if (du[h] == 0) {
                goto done;                     /* end marker                  */
            }
            if (cur_level == -1 && lv[h] == 0) {
                continue;                      /* skip leading space          */
            }
            if (lv[h] == cur_level) {
                acc += du[h];
                continue;
            }
            if (cur_level != -1) {
                if (cnt >= IR_RAW_MAX_PULSES) {
                    overflow = true;
                    break;
                }
                out->raw[cnt++] = acc > 0xFFFF ? 0xFFFF : acc;
            }
            cur_level = lv[h];
            acc = du[h];
        }
    }
done:
    if (overflow) {
        s_reject_reason = "frame longer than the RX buffer";
        return false;
    }
    if (cur_level == 1) {                      /* final mark; trailing space dropped */
        if (cnt >= IR_RAW_MAX_PULSES) {
            s_reject_reason = "frame longer than the RX buffer";
            return false;
        }
        out->raw[cnt++] = acc;
    }
    if (cnt < IR_LEARN_MIN_PULSES) {
        static char reason[64];
        snprintf(reason, sizeof(reason), "only %u pulses (noise or a 'key held' repeat code)",
                 (unsigned)cnt);
        s_reject_reason = reason;
        return false;
    }

    if (decode_pulse_distance(out->raw, cnt, out)) {
        return true;
    }
    out->protocol = IR_PROTO_RAW;
    out->data = 0;
    out->raw_count = cnt;
    return true;
}

bool ir_learn_take(ir_code_t *out)
{
    size_t nsym;
    if (xQueueReceive(s_rx_queue, &nsym, 0) != pdTRUE) {
        return false;
    }
    s_frames_seen++;
    if (symbols_to_code(s_rx_buf, nsym, out)) {
        ESP_LOGI(TAG, "IR frame received (%u RMT symbols) -> accepted", (unsigned)nsym);
        ir_log_code("  ", out);
        return true;
    }
    s_frames_rejected++;
    ESP_LOGI(TAG, "IR frame received (%u RMT symbols) -> rejected: %s; still listening",
             (unsigned)nsym, s_reject_reason);
    /* Noise / repeat frame: keep listening. */
    if (s_rx_enabled) {
        rx_start_receive();
    }
    return false;
}

/* ------------------------------------------------------------- storage -- */

static void nvs_key(ir_button_t btn, char *key, size_t len)
{
    snprintf(key, len, "btn%02d", (int)btn);
}

esp_err_t ir_store_code(ir_button_t btn, const ir_code_t *code)
{
    if (btn >= IR_BTN_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t raw_bytes = code->protocol == IR_PROTO_RAW ? code->raw_count * sizeof(uint16_t) : 0;
    size_t len = sizeof(blob_header_t) + raw_bytes;
    uint8_t *blob = malloc(len);
    if (!blob) {
        return ESP_ERR_NO_MEM;
    }
    blob_header_t hdr = {
        .version = BLOB_VERSION,
        .protocol = (uint8_t)code->protocol,
        .raw_count = code->protocol == IR_PROTO_RAW ? code->raw_count : 0,
        .data = code->data,
    };
    memcpy(blob, &hdr, sizeof(hdr));
    memcpy(blob + sizeof(hdr), code->raw, raw_bytes);

    nvs_handle_t h;
    char key[8];
    nvs_key(btn, key, sizeof(key));
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, key, blob, len);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    free(blob);

    if (err == ESP_OK) {
        s_codes[btn] = *code;
        ESP_LOGI(TAG, "saved %s to NVS (key \"%s\", %u bytes)", k_names[btn], key, (unsigned)len);
    } else {
        ESP_LOGE(TAG, "saving %s failed: %s", k_names[btn], esp_err_to_name(err));
    }
    return err;
}

static void load_codes(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "no IR codes stored yet - say \"Remote programming\"");
        return;
    }
    const size_t max_len = sizeof(blob_header_t) + sizeof(((ir_code_t *)0)->raw);
    uint8_t *blob = malloc(max_len);
    for (int b = 0; blob && b < IR_BTN_COUNT; b++) {
        char key[8];
        nvs_key(b, key, sizeof(key));
        size_t len = max_len;
        if (nvs_get_blob(h, key, blob, &len) != ESP_OK || len < sizeof(blob_header_t)) {
            continue;
        }
        blob_header_t hdr;
        memcpy(&hdr, blob, sizeof(hdr));
        if (hdr.version != BLOB_VERSION || hdr.raw_count > IR_RAW_MAX_PULSES ||
            len != sizeof(hdr) + hdr.raw_count * sizeof(uint16_t)) {
            ESP_LOGW(TAG, "ignoring invalid stored code for %s", k_names[b]);
            continue;
        }
        s_codes[b].protocol = hdr.protocol;
        s_codes[b].data = hdr.data;
        s_codes[b].raw_count = hdr.raw_count;
        memcpy(s_codes[b].raw, blob + sizeof(hdr), hdr.raw_count * sizeof(uint16_t));
    }
    free(blob);
    nvs_close(h);

}

/* ------------------------------------------------------------------ TX -- */

static size_t encode_pulse_distance(const ir_code_t *c, uint16_t *p)
{
    size_t n = 0;
    p[n++] = c->protocol == IR_PROTO_NEC ? NEC_HDR_MARK : SAMSUNG_HDR_MARK;
    p[n++] = c->protocol == IR_PROTO_NEC ? NEC_HDR_SPACE : SAMSUNG_HDR_SPACE;
    for (int i = 0; i < 32; i++) {
        p[n++] = PD_BIT_MARK;
        p[n++] = (c->data & (1UL << i)) ? PD_ONE_SPACE : PD_ZERO_SPACE;
    }
    p[n++] = PD_BIT_MARK;
    return n;
}

static uint16_t clamp_dur(uint32_t d)
{
    return d == 0 ? 1 : (d > RMT_MAX_DURATION ? RMT_MAX_DURATION : d);
}

esp_err_t ir_send(ir_button_t btn)
{
    if (btn >= IR_BTN_COUNT || !ir_is_programmed(btn)) {
        ESP_LOGW(TAG, "button %s not programmed", btn < IR_BTN_COUNT ? k_names[btn] : "?");
        return ESP_ERR_NOT_FOUND;
    }
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);

    const ir_code_t *c = &s_codes[btn];
    const uint16_t *pulses;
    size_t n;
    if (c->protocol == IR_PROTO_RAW) {
        pulses = c->raw;
        n = c->raw_count;
    } else {
        n = encode_pulse_distance(c, s_tx_pulses);
        pulses = s_tx_pulses;
    }

    size_t nsym = 0;
    for (size_t i = 0; i < n; i += 2) {
        s_tx_buf[nsym].level0 = 1;
        s_tx_buf[nsym].duration0 = clamp_dur(pulses[i]);
        s_tx_buf[nsym].level1 = 0;
        s_tx_buf[nsym].duration1 = clamp_dur(i + 1 < n ? pulses[i + 1] : TX_TRAILING_SPACE);
        nsym++;
    }

    const rmt_transmit_config_t tx_cfg = { .loop_count = 0 };
    esp_err_t err = ESP_OK;
    for (int f = 0; f < IR_TX_FRAMES_PER_PRESS && err == ESP_OK; f++) {
        if (f > 0) {
            vTaskDelay(pdMS_TO_TICKS(IR_TX_FRAME_GAP_MS));
        }
        err = rmt_transmit(s_tx, s_copy_enc, s_tx_buf, nsym * sizeof(rmt_symbol_word_t), &tx_cfg);
        if (err == ESP_OK) {
            err = rmt_tx_wait_all_done(s_tx, 1000);
        }
    }
    xSemaphoreGive(s_tx_mutex);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "send %s failed: %s", k_names[btn], esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "sent %s (%s, %u frame%s)", k_names[btn], ir_protocol_name(c->protocol),
                 IR_TX_FRAMES_PER_PRESS, IR_TX_FRAMES_PER_PRESS > 1 ? "s" : "");
    }
    return err;
}

/* ------------------------------------------------------------ logging -- */

const char *ir_protocol_name(ir_protocol_t p)
{
    switch (p) {
    case IR_PROTO_NEC:     return "NEC";
    case IR_PROTO_SAMSUNG: return "SAMSUNG32";
    case IR_PROTO_RAW:     return "RAW";
    default:               return "none";
    }
}

void ir_log_code(const char *prefix, const ir_code_t *c)
{
    if (c->protocol == IR_PROTO_NEC || c->protocol == IR_PROTO_SAMSUNG) {
        uint8_t b0 = c->data, b1 = c->data >> 8, b2 = c->data >> 16, b3 = c->data >> 24;
        ESP_LOGI(TAG, "%sprotocol %s, code 0x%08lX (address 0x%02X/0x%02X, command 0x%02X, "
                 "inverted 0x%02X%s)", prefix, ir_protocol_name(c->protocol),
                 (unsigned long)c->data, b0, b1, b2, b3,
                 (uint8_t)(b2 ^ b3) == 0xFF ? "" : " - check byte mismatch");
        return;
    }
    if (c->protocol != IR_PROTO_RAW) {
        ESP_LOGI(TAG, "%snot programmed", prefix);
        return;
    }
    uint32_t total = 0;
    for (int i = 0; i < c->raw_count; i++) {
        total += c->raw[i];
    }
    ESP_LOGI(TAG, "%sprotocol not recognised -> stored as RAW: %u pulses, frame %lu us",
             prefix, c->raw_count, (unsigned long)total);
    /* First pulses: mark/space pairs in microseconds */
    char line[128];
    int len = 0;
    for (int i = 0; i < c->raw_count && i < 16 && len < (int)sizeof(line) - 16; i++) {
        len += snprintf(line + len, sizeof(line) - len, "%s%u", i ? (i & 1 ? "/" : " ") : "", c->raw[i]);
    }
    ESP_LOGI(TAG, "%s  pulses (mark/space us): %s%s", prefix, line, c->raw_count > 16 ? " ..." : "");
}

void ir_log_table(void)
{
    int n = 0;
    ESP_LOGI(TAG, "---- stored IR codes ----");
    for (int b = 0; b < IR_BTN_COUNT; b++) {
        const ir_code_t *c = &s_codes[b];
        n += ir_is_programmed(b);
        if (c->protocol == IR_PROTO_RAW) {
            ESP_LOGI(TAG, "  %-5s : RAW, %u pulses", k_names[b], c->raw_count);
        } else if (c->protocol != IR_PROTO_NONE) {
            ESP_LOGI(TAG, "  %-5s : %s 0x%08lX", k_names[b], ir_protocol_name(c->protocol),
                     (unsigned long)c->data);
        } else {
            ESP_LOGW(TAG, "  %-5s : NOT PROGRAMMED", k_names[b]);
        }
    }
    ESP_LOGI(TAG, "---- %d of %d buttons programmed ----", n, IR_BTN_COUNT);
}

void ir_learn_stats(uint32_t *seen, uint32_t *rejected, bool reset)
{
    if (seen) {
        *seen = s_frames_seen;
    }
    if (rejected) {
        *rejected = s_frames_rejected;
    }
    if (reset) {
        s_frames_seen = s_frames_rejected = 0;
    }
}

/* ----------------------------------------------------------- self test -- */

ir_rx_pin_state_t ir_check_receiver_pin(void)
{
    /* RMT owns the pin, but the input can still be read and its pulls
     * changed. The TSOP idles HIGH (its own pull-up). */
    int lows_up = 0, highs_down = 0;
    const int samples = 20;

    gpio_set_pull_mode(PIN_IR_RX, GPIO_PULLUP_ONLY);
    vTaskDelay(pdMS_TO_TICKS(5));
    for (int i = 0; i < samples; i++) {
        lows_up += gpio_get_level(PIN_IR_RX) == 0;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    gpio_set_pull_mode(PIN_IR_RX, GPIO_PULLDOWN_ONLY);
    vTaskDelay(pdMS_TO_TICKS(5));
    for (int i = 0; i < samples; i++) {
        highs_down += gpio_get_level(PIN_IR_RX) == 1;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    gpio_set_pull_mode(PIN_IR_RX, GPIO_FLOATING);

    ESP_LOGD(TAG, "RX pin test: low with pull-up %d/%d, high with pull-down %d/%d",
             lows_up, samples, highs_down, samples);
    if (lows_up == samples) {
        return IR_RX_PIN_STUCK_LOW;      /* shorted to GND / wrong pinout   */
    }
    if (highs_down == samples) {
        return IR_RX_PIN_OK;             /* something drives it high: TSOP  */
    }
    if (lows_up > samples / 4) {
        return IR_RX_PIN_ACTIVITY;       /* toggling: IR light / interference */
    }
    return IR_RX_PIN_UNCONFIRMED;        /* could be weak pull-up or nothing */
}

/* Loopback frame: unusual 3000/1500 us header (no TV protocol uses it, so
 * the TV ignores it) and 10 pulse-distance bits, so both short and long
 * spaces are checked. Mark first, ends with a mark. */
static const uint16_t k_loop_pattern[] = {
    3000, 1500,
    500, 500,  500, 1500,  500, 500,  500, 1500,  500, 1500,
    500, 500,  500, 500,   500, 1500, 500, 500,   500, 1500,
    500,
};
#define LOOP_PULSES (sizeof(k_loop_pattern) / sizeof(k_loop_pattern[0]))

static esp_err_t transmit_pulses(const uint16_t *p, size_t n)
{
    size_t nsym = 0;
    for (size_t i = 0; i < n; i += 2) {
        s_tx_buf[nsym].level0 = 1;
        s_tx_buf[nsym].duration0 = clamp_dur(p[i]);
        s_tx_buf[nsym].level1 = 0;
        s_tx_buf[nsym].duration1 = clamp_dur(i + 1 < n ? p[i + 1] : TX_TRAILING_SPACE);
        nsym++;
    }
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    const rmt_transmit_config_t tx_cfg = { .loop_count = 0 };
    esp_err_t err = rmt_transmit(s_tx, s_copy_enc, s_tx_buf, nsym * sizeof(rmt_symbol_word_t), &tx_cfg);
    if (err == ESP_OK) {
        err = rmt_tx_wait_all_done(s_tx, 200);
    }
    xSemaphoreGive(s_tx_mutex);
    return err;
}

bool ir_loopback_test(ir_loopback_result_t *r)
{
    static ir_code_t rx;
    memset(r, 0, sizeof(*r));
    r->pulses_expected = LOOP_PULSES;

    ESP_LOGI(TAG, "loopback: sending %d test frames (%u pulses each) GPIO%d -> GPIO%d, tolerance +/-%d us",
             IR_LOOPBACK_FRAMES, (unsigned)LOOP_PULSES, PIN_IR_TX, PIN_IR_RX, IR_LOOPBACK_TOLERANCE_US);

    for (int f = 0; f < IR_LOOPBACK_FRAMES; f++) {
        ir_learn_arm();
        vTaskDelay(pdMS_TO_TICKS(5));
        esp_err_t err = transmit_pulses(k_loop_pattern, LOOP_PULSES);
        r->frames_sent++;
        if (err != ESP_OK) {
            r->tx_error = true;
            ESP_LOGE(TAG, "loopback frame %d: transmit FAILED (%s)", f + 1, esp_err_to_name(err));
            ir_learn_disarm();
            continue;
        }

        size_t nsym = 0;
        bool got = xQueueReceive(s_rx_queue, &nsym, pdMS_TO_TICKS(100)) == pdTRUE;
        ir_learn_disarm();
        if (!got || nsym == 0) {
            ESP_LOGW(TAG, "loopback frame %d: NOTHING received", f + 1);
            vTaskDelay(pdMS_TO_TICKS(IR_LOOPBACK_GAP_MS));
            continue;
        }
        r->frames_received++;

        /* Convert without the learning filters (noise limit / decoding). */
        bool parsed = symbols_to_code(s_rx_buf, nsym, &rx);
        int count = parsed ? (rx.protocol == IR_PROTO_RAW ? rx.raw_count : 0) : 0;
        r->pulses_last = count;
        if (count != (int)LOOP_PULSES) {
            ESP_LOGW(TAG, "loopback frame %d: received %d pulses, expected %u - signal distorted",
                     f + 1, count, (unsigned)LOOP_PULSES);
            vTaskDelay(pdMS_TO_TICKS(IR_LOOPBACK_GAP_MS));
            continue;
        }

        int worst = 0, worst_idx = 0;
        for (size_t i = 0; i < LOOP_PULSES; i++) {
            int dev = (int)rx.raw[i] - (int)k_loop_pattern[i];
            if (abs(dev) > abs(worst)) {
                worst = dev;
                worst_idx = i;
            }
            if ((i & 1) == 0 && abs(dev) > abs(r->worst_mark_dev_us)) {
                r->worst_mark_dev_us = dev;
            }
            if ((i & 1) == 1 && abs(dev) > abs(r->worst_space_dev_us)) {
                r->worst_space_dev_us = dev;
            }
        }
        if (abs(worst) <= IR_LOOPBACK_TOLERANCE_US) {
            r->frames_matched++;
            ESP_LOGI(TAG, "loopback frame %d: OK, all %u pulses match (worst %+d us)", f + 1,
                     (unsigned)LOOP_PULSES, worst);
        } else {
            ESP_LOGW(TAG, "loopback frame %d: pulse %d (%s) is %u us, sent %u us (%+d us) - out of tolerance",
                     f + 1, worst_idx + 1, worst_idx & 1 ? "space" : "mark", rx.raw[worst_idx],
                     k_loop_pattern[worst_idx], worst);
        }
        vTaskDelay(pdMS_TO_TICKS(IR_LOOPBACK_GAP_MS));
    }
    /* The learning statistics should not count our own frames. */
    ir_learn_stats(NULL, NULL, true);

    ESP_LOGI(TAG, "loopback: %d sent, %d received, %d correct; worst mark %+d us, worst space %+d us",
             r->frames_sent, r->frames_received, r->frames_matched, r->worst_mark_dev_us,
             r->worst_space_dev_us);
    return r->frames_matched == r->frames_sent;
}

const char *ir_loopback_hint(const ir_loopback_result_t *r, ir_rx_pin_state_t pin)
{
    if (r->tx_error) {
        return "RMT transmit error (software / GPIO conflict)";
    }
    if (r->frames_matched == r->frames_sent) {
        return "transmitter and receiver work";
    }
    if (r->frames_received == 0) {
        if (pin == IR_RX_PIN_STUCK_LOW) {
            return "receiver output stuck low: TSOP pinout (OUT, GND, VCC) or short";
        }
        return "nothing received: check LED polarity, 2N2222A pinout (E-B-C), 1k base resistor "
               "from GPIO4, 33-47R from 5V; TSOP 3V3 via 100R, GND, OUT->GPIO16";
    }
    if (r->frames_matched == 0) {
        return "signal received but distorted: receiver overloaded (LED too close / too strong), "
               "reflections, or wrong carrier frequency";
    }
    return "some frames lost or distorted: weak or unstable signal / interference";
}

/* ---------------------------------------------------------------- misc -- */

const char *ir_button_name(ir_button_t btn)
{
    return btn < IR_BTN_COUNT ? k_names[btn] : "?";
}

bool ir_is_programmed(ir_button_t btn)
{
    return btn < IR_BTN_COUNT && s_codes[btn].protocol != IR_PROTO_NONE;
}

esp_err_t ir_init(void)
{
    s_rx_queue = xQueueCreate(1, sizeof(size_t));
    s_tx_mutex = xSemaphoreCreateMutex();
    if (!s_rx_queue || !s_tx_mutex) {
        return ESP_ERR_NO_MEM;
    }

    /* RX first: it needs several consecutive RMT memory blocks. */
    rmt_rx_channel_config_t rx_cfg = {
        .gpio_num = PIN_IR_RX,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RMT_RESOLUTION_HZ,
        .mem_block_symbols = IR_RX_MEM_SYMBOLS,
        .flags.invert_in = true,              /* TSOP output is active low  */
    };
    ESP_ERROR_CHECK(rmt_new_rx_channel(&rx_cfg, &s_rx));
    rmt_rx_event_callbacks_t cbs = { .on_recv_done = rx_done_cb };
    ESP_ERROR_CHECK(rmt_rx_register_event_callbacks(s_rx, &cbs, NULL));

    rmt_tx_channel_config_t tx_cfg = {
        .gpio_num = PIN_IR_TX,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RMT_RESOLUTION_HZ,
        .mem_block_symbols = 64,
        .trans_queue_depth = 4,
    };
    ESP_ERROR_CHECK(rmt_new_tx_channel(&tx_cfg, &s_tx));
    rmt_carrier_config_t carrier = {
        .frequency_hz = IR_CARRIER_HZ,
        .duty_cycle = IR_CARRIER_DUTY,
    };
    ESP_ERROR_CHECK(rmt_apply_carrier(s_tx, &carrier));
    rmt_copy_encoder_config_t enc_cfg = {};
    ESP_ERROR_CHECK(rmt_new_copy_encoder(&enc_cfg, &s_copy_enc));
    ESP_ERROR_CHECK(rmt_enable(s_tx));

    ESP_LOGI(TAG, "RMT ready: RX GPIO%d (%d symbols), TX GPIO%d (%d Hz carrier, %.0f%% duty)",
             PIN_IR_RX, IR_RX_MEM_SYMBOLS, PIN_IR_TX, IR_CARRIER_HZ, IR_CARRIER_DUTY * 100);
    load_codes();
    ir_log_table();
    return ESP_OK;
}
