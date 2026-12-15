/*
 * audio.c - DFPlayer Mini driver. See audio.h.
 *
 * Serial frame (9600 baud, both directions):
 *   7E FF 06 CMD FEEDBACK PARAM_H PARAM_L CHECKSUM_H CHECKSUM_L EF
 * The checksum is the negated 16-bit sum of the bytes FF..PARAM_L.
 */
#include "audio.h"

#include <stdint.h>
#include <stdlib.h>

#include "app_config.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "audio";

#define PLAYER_UART         UART_NUM_2
#define FRAME_LEN           10
#define VOLUME_MAX          30

/* Commands */
#define CMD_SET_VOLUME      0x06
#define CMD_SELECT_DEVICE   0x09        /* 2 = SD card                       */
#define CMD_RESET           0x0C
#define CMD_PLAY_MP3_FOLDER 0x12        /* plays /mp3/NNNN.mp3               */
#define CMD_STOP            0x16
#define CMD_QUERY_STATUS    0x42        /* low byte 1 = playing              */
#define CMD_QUERY_VOLUME    0x43
#define CMD_QUERY_FILES     0x48        /* number of files on the SD card    */
/* Sent by the player on its own */
#define EVT_CARD_INSERTED   0x3A
#define EVT_CARD_REMOVED    0x3B
#define EVT_TRACK_FINISHED  0x3D
#define EVT_READY           0x3F        /* after power-up / reset            */
#define EVT_ERROR           0x40

typedef struct {
    uint8_t cmd;
    uint16_t param;
} frame_t;

static SemaphoreHandle_t s_mutex;
static bool s_online;
static bool s_apply_volume;              /* player restarted: volume is lost */
static int s_volume_pct = AUDIO_VOLUME_PERCENT;
static int64_t s_last_tx_ms;
static bool s_finished;                  /* set by incoming frames, cleared  */
static bool s_failed;                    /* when a new prompt is started     */
static bool s_busy_works;                /* BUSY was seen LOW during playback */
static bool s_busy_stuck;                /* BUSY is LOW while nothing plays  */
static bool s_busy_warned;
static int64_t s_busy_low_since = -1;
static uint8_t s_rx[FRAME_LEN];
static int s_rx_len;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool is_busy(void)
{
    return gpio_get_level(PIN_DFPLAYER_BUSY) == 0;      /* LOW = playing */
}

static const char *error_text(uint16_t code)
{
    switch (code) {
    case 1:  return "player busy or card not ready";
    case 2:  return "player is sleeping";
    case 3:  return "serial frame error";
    case 4:  return "checksum error";
    case 5:  return "file number out of range";
    case 6:  return "file not found";
    default: return "unknown error";
    }
}

/* -------------------------------------------------------------- frames -- */

static uint16_t checksum(const uint8_t *f)
{
    uint16_t sum = 0;
    for (int i = 1; i <= 6; i++) {
        sum += f[i];
    }
    return (uint16_t)-sum;
}

/* The player drops commands that follow each other too quickly. */
static void wait_cmd_gap(void)
{
    int64_t wait = s_last_tx_ms + DFPLAYER_CMD_GAP_MS - now_ms();
    if (wait > 0) {
        vTaskDelay(pdMS_TO_TICKS(wait));
    }
}

static void send_cmd(uint8_t cmd, uint16_t param)
{
    wait_cmd_gap();
    uint8_t f[FRAME_LEN] = { 0x7E, 0xFF, 0x06, cmd, 0x00, param >> 8, param & 0xFF, 0, 0, 0xEF };
    uint16_t sum = checksum(f);
    f[7] = sum >> 8;
    f[8] = sum & 0xFF;
    uart_write_bytes(PLAYER_UART, f, sizeof(f));
    uart_wait_tx_done(PLAYER_UART, pdMS_TO_TICKS(100));
    s_last_tx_ms = now_ms();
}

/* Bookkeeping common to every received frame. */
static void note_frame(const frame_t *f)
{
    if (!s_online) {
        s_online = true;
        ESP_LOGI(TAG, "DFPlayer answers on the UART");
    }
    switch (f->cmd) {
    case EVT_CARD_INSERTED:
        ESP_LOGI(TAG, "DFPlayer: SD card inserted");
        break;
    case EVT_CARD_REMOVED:
        ESP_LOGE(TAG, "DFPlayer: SD card REMOVED - no prompts");
        s_failed = true;
        break;
    case EVT_READY:
        ESP_LOGI(TAG, "DFPlayer started, SD card %s", (f->param & 0x02) ? "found" : "NOT FOUND");
        s_apply_volume = true;
        break;
    case EVT_ERROR:
        ESP_LOGW(TAG, "DFPlayer error %u: %s", f->param, error_text(f->param));
        s_failed = true;
        break;
    case EVT_TRACK_FINISHED:
        s_finished = true;
        break;
    default:
        break;
    }
}

/* Waits up to timeout_ms for one valid frame. */
static bool read_frame(frame_t *out, int timeout_ms)
{
    const int64_t end = now_ms() + timeout_ms;
    for (;;) {
        int64_t left = end - now_ms();
        uint8_t b;
        if (uart_read_bytes(PLAYER_UART, &b, 1, left > 0 ? pdMS_TO_TICKS(left) : 0) != 1) {
            return false;
        }
        if (s_rx_len == 0 && b != 0x7E) {
            continue;                                   /* look for a start byte */
        }
        s_rx[s_rx_len++] = b;
        if (s_rx_len == 2 && b != 0xFF) {
            s_rx_len = 0;
            continue;
        }
        if (s_rx_len < FRAME_LEN) {
            continue;
        }
        s_rx_len = 0;
        if (s_rx[9] != 0xEF || checksum(s_rx) != ((s_rx[7] << 8) | s_rx[8])) {
            ESP_LOGW(TAG, "damaged frame from the DFPlayer ignored");
            continue;
        }
        out->cmd = s_rx[3];
        out->param = (s_rx[5] << 8) | s_rx[6];
        note_frame(out);
        return true;
    }
}

/* Process everything that arrived since the last call. */
static void drain(void)
{
    frame_t f;
    while (read_frame(&f, 0)) {
    }
}

/* Returns the answer to a query, or -1. */
static int query(uint8_t cmd)
{
    drain();
    send_cmd(cmd, 0);
    const int64_t end = now_ms() + DFPLAYER_REPLY_TIMEOUT_MS;
    frame_t f;
    while (now_ms() < end && read_frame(&f, (int)(end - now_ms()))) {
        if (f.cmd == cmd) {
            return f.param;
        }
        if (f.cmd == EVT_ERROR) {
            break;
        }
    }
    return -1;
}

static void set_player_volume(void)
{
    send_cmd(CMD_SET_VOLUME, VOLUME_MAX * s_volume_pct / 100);
    s_apply_volume = false;
}

void audio_set_volume_percent(int percent)
{
    s_volume_pct = percent < 0 ? 0 : (percent > 100 ? 100 : percent);
    if (s_mutex) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        set_player_volume();
        xSemaphoreGive(s_mutex);
    }
    ESP_LOGI(TAG, "DFPlayer volume %d%% (%d/%d)", s_volume_pct, VOLUME_MAX * s_volume_pct / 100, VOLUME_MAX);
}

/* ------------------------------------------------------------ playback -- */

/* The player's own reports (status query, "finished" message) decide when a
 * prompt starts and ends. BUSY is the fallback if it does not answer. */

static bool wait_idle(int timeout_ms)
{
    const int64_t end = now_ms() + timeout_ms;
    while (is_busy()) {
        if (now_ms() >= end) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;
}

/* True if BUSY has been LOW long enough to be more than a glitch. */
static bool busy_is_low(void)
{
    if (s_busy_stuck || !is_busy()) {
        s_busy_low_since = -1;
        return false;
    }
    if (s_busy_low_since < 0) {
        s_busy_low_since = now_ms();
    }
    return now_ms() - s_busy_low_since >= DFPLAYER_BUSY_STABLE_MS;
}

typedef enum { PLAYER_NO_ANSWER, PLAYER_STOPPED, PLAYER_PLAYING } player_state_t;

static player_state_t query_state(void)
{
    int r = query(CMD_QUERY_STATUS);
    if (r < 0) {
        return PLAYER_NO_ANSWER;
    }
    return (r & 0xFF) == 1 ? PLAYER_PLAYING : PLAYER_STOPPED;
}

/* Returns true once the prompt plays (or, if very short, has played). */
static bool start_prompt(const char *prompt)
{
    const int track = atoi(prompt);                     /* leading NNNN */

    drain();
    s_busy_stuck = false;
    if (is_busy()) {
        send_cmd(CMD_STOP, 0);
        if (!wait_idle(500)) {
            ESP_LOGE(TAG, "BUSY (GPIO%d) stays LOW although nothing should play - shorted to GND, "
                     "or DFPlayer without power?", PIN_DFPLAYER_BUSY);
            s_busy_stuck = true;
            s_busy_works = false;
        }
    }
    wait_cmd_gap();
    drain();                       /* late messages about the previous prompt */
    s_finished = false;
    s_failed = false;
    s_busy_low_since = -1;
    send_cmd(CMD_PLAY_MP3_FOLDER, track);

    const int64_t start = now_ms();
    int64_t next_query = start + DFPLAYER_STATUS_DELAY_MS;
    while (now_ms() - start < DFPLAYER_START_TIMEOUT_MS) {
        frame_t f;
        read_frame(&f, 10);
        if (s_failed) {
            return false;
        }
        if (s_finished && now_ms() - start < 100) {
            s_finished = false;    /* the player repeats this message: it is
                                    * still about the previous prompt */
        }
        if (s_finished) {
            return true;
        }
        if (busy_is_low()) {
            s_busy_works = true;
            return true;
        }
        if (s_online && now_ms() >= next_query) {
            if (query_state() == PLAYER_PLAYING) {
                return true;
            }
            next_query = now_ms() + DFPLAYER_STATUS_DELAY_MS;
        }
    }
    return s_finished;
}

static void wait_finished(const char *prompt)
{
    const int64_t start = now_ms();
    int64_t next_query = start + 1000;
    int64_t high_since = -1;
    bool was_low = false;                               /* BUSY, this prompt */
    int no_answer = 0;

    while (now_ms() - start < DFPLAYER_MAX_PLAY_MS) {
        frame_t f;
        read_frame(&f, 10);
        if (s_finished || s_failed) {
            return;
        }

        bool ask = false;
        if (busy_is_low()) {
            s_busy_works = was_low = true;
            high_since = -1;
        } else if (was_low && !is_busy()) {
            if (high_since < 0) {
                high_since = now_ms();
            }
            ask = now_ms() - high_since >= DFPLAYER_IDLE_STABLE_MS;
        }

        const bool uart_ok = s_online && no_answer < 2;
        if (!uart_ok) {
            if (ask) {
                return;                                 /* BUSY is all we have */
            }
            continue;
        }
        if (ask || now_ms() >= next_query) {
            player_state_t st = query_state();
            if (st == PLAYER_STOPPED) {
                return;
            }
            if (st == PLAYER_PLAYING) {
                was_low = false;
                no_answer = 0;
            } else {
                no_answer++;
            }
            next_query = now_ms() + 1000;
        }
    }
    ESP_LOGW(TAG, "%s still playing after %d ms - stopped", prompt, DFPLAYER_MAX_PLAY_MS);
    send_cmd(CMD_STOP, 0);
}

bool audio_play(const char *prompt)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    drain();
    if (s_apply_volume) {
        set_player_volume();
    }
    ESP_LOGI(TAG, "playing %s", prompt);
    const int64_t t0 = now_ms();
    bool ok = start_prompt(prompt);
    if (!ok) {
        ESP_LOGE(TAG, "%s did NOT play - is /mp3/%.4s.mp3 on the DFPlayer's SD card?%s", prompt, prompt,
                 s_online ? "" : " (the player has never answered: check its wiring and power)");
    } else {
        wait_finished(prompt);
        const int64_t took = now_ms() - t0;
        ESP_LOGI(TAG, "finished %s (%.1f s)", prompt, took / 1000.0);
        if (!s_busy_works && !s_busy_warned && took > 1000) {
            s_busy_warned = true;
            ESP_LOGW(TAG, "BUSY (GPIO%d) did not go LOW during playback - continuing with the player's "
                     "UART messages instead (reported once)", PIN_DFPLAYER_BUSY);
        }
    }
    xSemaphoreGive(s_mutex);
    return ok;
}

bool audio_check_prompt(const char *prompt)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    send_cmd(CMD_SET_VOLUME, 0);
    bool ok = start_prompt(prompt);
    send_cmd(CMD_STOP, 0);
    wait_idle(500);
    set_player_volume();
    xSemaphoreGive(s_mutex);
    if (ok) {
        ESP_LOGI(TAG, "  ok       %s", prompt);
    } else {
        ESP_LOGW(TAG, "  MISSING  %s (/mp3/%.4s.mp3)", prompt, prompt);
    }
    return ok;
}

/* -------------------------------------------------------------- status -- */

bool audio_player_online(void)
{
    return s_online;
}

/* With the pull-down on, an idle BUSY output still reads HIGH, an open wire
 * reads LOW. Only meaningful while nothing plays. */
static bool busy_wire_driven(void)
{
    gpio_set_pull_mode(PIN_DFPLAYER_BUSY, GPIO_PULLDOWN_ONLY);
    vTaskDelay(pdMS_TO_TICKS(10));
    bool high = gpio_get_level(PIN_DFPLAYER_BUSY) == 1;
    gpio_set_pull_mode(PIN_DFPLAYER_BUSY, GPIO_PULLUP_ONLY);
    vTaskDelay(pdMS_TO_TICKS(10));
    return high;
}

const char *audio_busy_problem(void)
{
    if (s_busy_works) {
        return NULL;
    }
    if (s_busy_stuck) {
        return "always LOW: shorted to GND";
    }
    if (!busy_wire_driven()) {
        return "no signal on the wire: open, loose or on an unconnected pin";
    }
    return "always HIGH: probably on the wrong DFPlayer pin (BUSY is pin 16, opposite VCC)";
}

audio_status_t audio_player_check(void)
{
    audio_status_t st = { .online = false, .files = -1, .volume = -1 };
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    drain();
    set_player_volume();
    st.volume = query(CMD_QUERY_VOLUME);
    st.files = query(CMD_QUERY_FILES);
    st.online = st.volume >= 0 || st.files >= 0;
    s_online = st.online;
    xSemaphoreGive(s_mutex);

    if (st.online) {
        ESP_LOGI(TAG, "DFPlayer: volume %d/%d, %d file(s) on its SD card (-1 = no answer)", st.volume,
                 VOLUME_MAX, st.files);
    } else {
        ESP_LOGW(TAG, "DFPlayer does not answer. Check: 5V and GND, GPIO%d -> 1k -> RX (pin 2), "
                 "TX (pin 3) -> GPIO%d", PIN_DFPLAYER_TX, PIN_DFPLAYER_RX);
    }
    return st;
}

esp_err_t audio_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        return ESP_ERR_NO_MEM;
    }

    const gpio_config_t busy = {
        .pin_bit_mask = 1ULL << PIN_DFPLAYER_BUSY,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,               /* wire missing = "not playing" */
    };
    ESP_ERROR_CHECK(gpio_config(&busy));

    const uart_config_t cfg = {
        .baud_rate = 9600,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(PLAYER_UART, 512, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(PLAYER_UART, &cfg));
    /* Must be set explicitly: the UART2 default pins are the IR receiver
     * and the button. */
    ESP_ERROR_CHECK(uart_set_pin(PLAYER_UART, PIN_DFPLAYER_TX, PIN_DFPLAYER_RX, UART_PIN_NO_CHANGE,
                                 UART_PIN_NO_CHANGE));
    ESP_LOGI(TAG, "DFPlayer UART ready: TX GPIO%d, RX GPIO%d, BUSY GPIO%d", PIN_DFPLAYER_TX,
             PIN_DFPLAYER_RX, PIN_DFPLAYER_BUSY);

    /* Known state also when only the ESP32 was restarted. */
    uart_flush_input(PLAYER_UART);
    send_cmd(CMD_RESET, 0);
    const int64_t end = now_ms() + DFPLAYER_BOOT_WAIT_MS;
    frame_t f;
    bool ready = false;
    while (!ready && now_ms() < end) {
        ready = read_frame(&f, 100) && f.cmd == EVT_READY;
    }
    if (!ready) {
        ESP_LOGW(TAG, "no start-up message from the DFPlayer within %d ms", DFPLAYER_BOOT_WAIT_MS);
    }
    send_cmd(CMD_SELECT_DEVICE, 2);
    vTaskDelay(pdMS_TO_TICKS(200));
    return ready ? ESP_OK : ESP_ERR_TIMEOUT;
}
