/*
 * ir.h - IR remote learning (TSOP4838 / RMT RX), storage (NVS) and
 * transmission (TSAL6200 / RMT TX with 38 kHz carrier).
 *
 * NEC and Samsung32 frames are decoded and stored as a 32-bit code;
 * anything else is stored as raw mark/space timings and replayed as-is.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* Order = programming-wizard order. */
typedef enum {
    IR_BTN_POWER = 0,
    IR_BTN_CH_UP,
    IR_BTN_CH_DOWN,
    IR_BTN_0, IR_BTN_1, IR_BTN_2, IR_BTN_3, IR_BTN_4,
    IR_BTN_5, IR_BTN_6, IR_BTN_7, IR_BTN_8, IR_BTN_9,
    IR_BTN_VOL_UP,
    IR_BTN_VOL_DOWN,
    IR_BTN_COUNT
} ir_button_t;

typedef enum {
    IR_PROTO_NONE = 0,
    IR_PROTO_NEC,
    IR_PROTO_SAMSUNG,
    IR_PROTO_RAW,
} ir_protocol_t;

/* RX buffer size in RMT symbols (multiple of 64 on ESP32). */
#define IR_RX_MEM_SYMBOLS   256
#define IR_RAW_MAX_PULSES   (IR_RX_MEM_SYMBOLS * 2)

typedef struct {
    ir_protocol_t protocol;
    uint32_t data;                         /* NEC / Samsung: 32 bits, LSB first */
    uint16_t raw_count;                    /* RAW: number of pulses, mark first */
    uint16_t raw[IR_RAW_MAX_PULSES];       /* RAW: durations in microseconds   */
} ir_code_t;

esp_err_t ir_init(void);

const char *ir_button_name(ir_button_t btn);
bool ir_is_programmed(ir_button_t btn);

/* Blocking: transmits one button press. */
esp_err_t ir_send(ir_button_t btn);

/* Learning */
void ir_learn_arm(void);                 /* start listening for one frame   */
void ir_learn_disarm(void);              /* stop listening, drop pending    */
bool ir_learn_take(ir_code_t *out);      /* non-blocking; true = valid frame */
esp_err_t ir_store_code(ir_button_t btn, const ir_code_t *code);
/* Frames received / rejected since the last reset. */
void ir_learn_stats(uint32_t *seen, uint32_t *rejected, bool reset);

/* Logging */
const char *ir_protocol_name(ir_protocol_t p);
void ir_log_code(const char *prefix, const ir_code_t *code);
void ir_log_table(void);

/* Self test */
typedef enum {
    IR_RX_PIN_OK,             /* receiver detected (pin held high)          */
    IR_RX_PIN_UNCONFIRMED,    /* pin not driven: receiver may be missing    */
    IR_RX_PIN_STUCK_LOW,      /* pin held low: short or wrong pinout        */
    IR_RX_PIN_ACTIVITY,       /* pin toggling: IR light or interference     */
} ir_rx_pin_state_t;
ir_rx_pin_state_t ir_check_receiver_pin(void);
/* Loopback test: the LED sends IR_LOOPBACK_FRAMES test frames (a pattern no
 * TV reacts to) and the receiver must capture each one with the right number
 * of pulses and every duration within IR_LOOPBACK_TOLERANCE_US.
 * Requires the receiver to see the LED (mounting). True = all frames OK. */
typedef struct {
    int frames_sent;
    int frames_received;
    int frames_matched;
    int pulses_expected;
    int pulses_last;           /* pulses in the last received frame */
    int worst_mark_dev_us;     /* received - sent, largest magnitude */
    int worst_space_dev_us;
    bool tx_error;
} ir_loopback_result_t;
bool ir_loopback_test(ir_loopback_result_t *result);
/* One-line explanation of a loopback result (what to check). */
const char *ir_loopback_hint(const ir_loopback_result_t *result, ir_rx_pin_state_t pin);
