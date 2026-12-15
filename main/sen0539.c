/*
 * sen0539.c - DFRobot SEN0539 (DF2301Q) I2C driver.
 * Register map taken from the DFRobot_DF2301Q library.
 */
#include "sen0539.h"

#include "app_config.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define REG_CMDID       0x02
#define REG_PLAY_CMDID  0x03
#define REG_SET_MUTE    0x04
#define REG_SET_VOLUME  0x05
#define REG_WAKE_TIME   0x06

static const char *TAG = "sen0539";

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static bool s_online;
static uint32_t s_err_count;      /* consecutive I2C failures while polling */
static int64_t s_last_err_log_ms;
static int64_t s_next_retry_ms;   /* while offline: poll slowly */

/* Poll statistics (reset every SEN0539_POLL_STATS_INTERVAL_MS) */
static struct {
    uint32_t reads;
    uint32_t errors;
    uint32_t ids;
    uint8_t last_id;
    esp_err_t last_err;
    int64_t since_ms;
} s_stats;
static int64_t s_last_poll_ms;
static int64_t s_last_err_warn_ms;
static uint32_t s_err_suppressed;
static bool s_reads_ok;           /* a read method that returns real data was found */

/* How registers are read - chosen at boot by calibrate(). */
typedef struct {
    uint32_t hz;            /* SCL frequency                                  */
    bool rstart;            /* true: write + repeated START + read            */
    uint16_t gap_ms;        /* pause between register write and read (STOP)   */
} read_mode_t;
static read_mode_t s_mode = { SEN0539_I2C_FREQ_HZ, false, 0 };

static void describe_mode(const read_mode_t *m, char *buf, size_t len)
{
    if (m->rstart) {
        snprintf(buf, len, "%lu Hz, repeated START", (unsigned long)m->hz);
    } else {
        snprintf(buf, len, "%lu Hz, STOP + %u ms pause", (unsigned long)m->hz, m->gap_ms);
    }
}

static esp_err_t set_speed(uint32_t hz)
{
    if (s_dev) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SEN0539_I2C_ADDR,
        .scl_speed_hz = hz,
        /* The module stretches the clock; allow it (hardware timeout). */
        .scl_wait_us = SEN0539_I2C_SCL_WAIT_US,
    };
    esp_err_t err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (err == ESP_OK) {
        s_mode.hz = hz;
    }
    return err;
}

/* After a failed transfer the ESP32 I2C state machine can stay stuck (the
 * IDF driver does not reset it after a *software* timeout), so every later
 * transfer would fail too. Reset the controller and clock out a slave that
 * may be holding SDA low. */
static void bus_recover(void)
{
    esp_err_t err = i2c_master_bus_reset(s_bus);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "bus reset failed: %s", esp_err_to_name(err));
    }
}

static esp_err_t write_reg(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    esp_err_t err = i2c_master_transmit(s_dev, buf, sizeof(buf), SEN0539_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        bus_recover();
    }
    return err;
}

static esp_err_t read_reg(uint8_t reg, uint8_t *val)
{
    esp_err_t err;
    if (s_mode.rstart) {
        err = i2c_master_transmit_receive(s_dev, &reg, 1, val, 1, SEN0539_I2C_TIMEOUT_MS);
    } else {
        /* As the DFRobot Arduino library: write register, STOP, read. */
        err = i2c_master_transmit(s_dev, &reg, 1, SEN0539_I2C_TIMEOUT_MS);
        if (err == ESP_OK) {
            if (s_mode.gap_ms) {
                vTaskDelay(pdMS_TO_TICKS(s_mode.gap_ms));
            }
            err = i2c_master_receive(s_dev, val, 1, SEN0539_I2C_TIMEOUT_MS);
        }
    }
    if (err != ESP_OK) {
        bus_recover();
    }
    return err;
}

/* Explain a failure: idle line levels and which addresses answer. */
static void diagnose_bus(void)
{
    /* The driver configures both pins as open-drain input/output, so their
     * real level can be read. Idle bus = both HIGH (pull-ups). */
    int sda = gpio_get_level(PIN_I2C_SDA);
    int scl = gpio_get_level(PIN_I2C_SCL);
    ESP_LOGW(TAG, "diagnosis: idle line levels SDA(GPIO%d)=%s, SCL(GPIO%d)=%s (both should be HIGH)",
             PIN_I2C_SDA, sda ? "HIGH" : "LOW", PIN_I2C_SCL, scl ? "HIGH" : "LOW");
    if (!scl) {
        ESP_LOGE(TAG, "  SCL is held LOW: module still booting / stretching the clock, "
                 "module not powered (an unpowered module pulls the lines down), or SCL shorted to GND");
    }
    if (!sda) {
        ESP_LOGE(TAG, "  SDA is held LOW: module stuck mid-transfer (power-cycle it) or SDA shorted to GND");
    }
    if (!sda || !scl) {
        return;                    /* scanning a stuck bus only produces timeouts */
    }

    ESP_LOGW(TAG, "  scanning I2C bus...");
    int found = 0;
    for (uint16_t addr = 0x08; addr < 0x78; addr++) {
        if (i2c_master_probe(s_bus, addr, 20) == ESP_OK) {
            ESP_LOGW(TAG, "  device answers at 0x%02X%s", addr,
                     addr == SEN0539_I2C_ADDR ? " (SEN0539 address - ACK ok, register read failed)" : "");
            found++;
        }
    }
    if (found == 0) {
        ESP_LOGE(TAG, "  no device answers: check the module's mode switch is on I2C, "
                 "3V3/GND, SDA=GPIO%d -> D/T, SCL=GPIO%d -> C/R (not swapped)", PIN_I2C_SDA, PIN_I2C_SCL);
    } else if (found > 0) {
        bus_recover();
    }
}

static int s_volume_pct = SEN0539_VOLUME_PERCENT;   /* -1 = leave unchanged */

static uint8_t volume_level(void)
{
    const int span = SEN0539_VOLUME_LEVEL_MAX - SEN0539_VOLUME_LEVEL_MIN;
    return SEN0539_VOLUME_LEVEL_MIN + (span * s_volume_pct + 50) / 100;
}

static esp_err_t apply_volume(void)
{
    const uint8_t level = volume_level();
    uint8_t current = 0;
    bool known = s_reads_ok && read_reg(REG_SET_VOLUME, &current) == ESP_OK;
    if (known && current == level) {
        ESP_LOGI(TAG, "module volume already %u (%d%% of %d..%d)", level, s_volume_pct,
                 SEN0539_VOLUME_LEVEL_MIN, SEN0539_VOLUME_LEVEL_MAX);
        return ESP_OK;
    }
    esp_err_t err = sen0539_set_volume(level);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to set module volume: %s", esp_err_to_name(err));
    } else if (known) {
        ESP_LOGI(TAG, "module volume %u -> %u (%d%% of %d..%d)", current, level, s_volume_pct,
                 SEN0539_VOLUME_LEVEL_MIN, SEN0539_VOLUME_LEVEL_MAX);
    } else {
        ESP_LOGI(TAG, "module volume set to %u (%d%% of %d..%d)", level, s_volume_pct,
                 SEN0539_VOLUME_LEVEL_MIN, SEN0539_VOLUME_LEVEL_MAX);
    }
    return err;
}

esp_err_t sen0539_set_volume_percent(int percent)
{
    s_volume_pct = percent < 0 ? 0 : (percent > 100 ? 100 : percent);
    if (!s_bus) {
        return ESP_ERR_INVALID_STATE;     /* before sen0539_init(): applied there */
    }
    if (!s_online) {
        ESP_LOGW(TAG, "module offline - volume %d%% is applied when it answers", s_volume_pct);
        return ESP_ERR_INVALID_STATE;
    }
    return apply_volume();
}

/* Apply our settings (at boot and after the link comes back). */
static void configure(uint8_t current_wake)
{
    ESP_LOGI(TAG, "module wake time: %u s", current_wake);
#if SEN0539_SET_WAKE_TIME_ON_BOOT
    if (current_wake != SEN0539_WAKE_TIME_S) {
        ESP_LOGI(TAG, "setting wake time to %d s", SEN0539_WAKE_TIME_S);
        if (sen0539_set_wake_time(SEN0539_WAKE_TIME_S) != ESP_OK) {
            ESP_LOGE(TAG, "failed to set wake time");
        }
    }
#endif
    if (s_volume_pct >= 0) {
        apply_volume();
    }
#if SEN0539_MUTE_BUILTIN_SPEAKER
    ESP_LOGI(TAG, "muting the module's own speaker");
    if (sen0539_set_mute(true) != ESP_OK) {
        ESP_LOGE(TAG, "failed to mute module speaker");
    }
#endif
    sen0539_flush();
}

/* Log registers 0x00..0x07 as read with the current mode. */
static void dump_registers(void)
{
    char line[96];
    int len = 0;
    for (uint8_t r = 0; r < 8; r++) {
        uint8_t v = 0;
        esp_err_t err = read_reg(r, &v);
        len += snprintf(line + len, sizeof(line) - len, err == ESP_OK ? " %02X=%u" : " %02X=ERR", r, v);
    }
    ESP_LOGI(TAG, "  registers:%s", line);
}

/* Write a known value to the wake-time register and find a way of reading
 * that returns it. Reading 0 from every register (with no I2C error) means
 * the read method does not suit this module. */
static bool calibrate(void)
{
#if SEN0539_AUTO_DETECT_READ_MODE
    static const uint32_t speeds[] = SEN0539_CAL_SPEEDS_HZ;
    static const read_mode_t modes[] = {
        { 0, false, 0 },
        { 0, true, 0 },
        { 0, false, 10 },
    };
    const uint8_t expect = SEN0539_WAKE_TIME_S;
    char desc[48];

    ESP_LOGI(TAG, "calibrating register reads: write wake time = %u, then read it back", expect);
    for (size_t sp = 0; sp < sizeof(speeds) / sizeof(speeds[0]); sp++) {
        if (set_speed(speeds[sp]) != ESP_OK) {
            continue;
        }
        if (write_reg(REG_WAKE_TIME, expect) != ESP_OK) {
            ESP_LOGW(TAG, "  %lu Hz: write failed", (unsigned long)speeds[sp]);
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(SEN0539_CAL_WRITE_SETTLE_MS));
        for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
            s_mode.rstart = modes[m].rstart;
            s_mode.gap_ms = modes[m].gap_ms;
            describe_mode(&s_mode, desc, sizeof(desc));
            uint8_t v = 0;
            esp_err_t err = read_reg(REG_WAKE_TIME, &v);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "  [%s] read error %s", desc, esp_err_to_name(err));
                continue;
            }
            ESP_LOGI(TAG, "  [%s] wake time reads %u %s", desc, v, v == expect ? "<- MATCH" : "");
            if (sp == 0 && m == 0) {
                dump_registers();
            }
            if (v == expect) {
                ESP_LOGI(TAG, "using read mode: %s", desc);
                return true;
            }
        }
    }
    ESP_LOGE(TAG, "no read mode returns the written value - every register reads 0.");
    ESP_LOGE(TAG, "  The module ACKs on I2C but its register reads do not work with this ESP32.");
    ESP_LOGE(TAG, "  Check: SEN0539 powered from 3V3 (not 5V) and sharing GND; its I2C/UART switch;");
    ESP_LOGE(TAG, "  try the module with DFRobot's Arduino example, or use its UART mode instead.");
    set_speed(SEN0539_I2C_FREQ_HZ);
    s_mode.rstart = false;
    s_mode.gap_ms = 0;
    return false;
#else
    return true;
#endif
}

bool sen0539_reads_ok(void)
{
    return s_reads_ok;
}

esp_err_t sen0539_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        return err;
    }
    err = set_speed(SEN0539_I2C_FREQ_HZ);
    if (err != ESP_OK) {
        return err;
    }

#if !SEN0539_I2C_DRIVER_LOGS
    /* Failures are reported by this driver (rate-limited, with the cause);
     * the IDF driver would print 3 lines for every failed poll. */
    esp_log_level_set("i2c.master", ESP_LOG_NONE);
#endif

    ESP_LOGI(TAG, "I2C bus ready: SDA GPIO%d, SCL GPIO%d, %d Hz, address 0x%02X, timeout %d ms",
             PIN_I2C_SDA, PIN_I2C_SCL, SEN0539_I2C_FREQ_HZ, SEN0539_I2C_ADDR, SEN0539_I2C_TIMEOUT_MS);

    /* The module needs some time after power-up before it answers. */
    uint8_t wake = 0;
    const int64_t start = esp_timer_get_time() / 1000;
    int attempts = 0;
    esp_err_t first_err = ESP_OK;
    for (;;) {
        attempts++;
        err = sen0539_get_wake_time(&wake);
        if (err == ESP_OK) {
            break;
        }
        if (first_err == ESP_OK) {
            first_err = err;
            ESP_LOGW(TAG, "no answer yet (%s) - module may still be booting, retrying for up to %d s",
                     esp_err_to_name(err), SEN0539_BOOT_WAIT_MS / 1000);
        }
        if (esp_timer_get_time() / 1000 - start >= SEN0539_BOOT_WAIT_MS) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "module NOT responding at 0x%02X after %d attempts (last error %s)",
                 SEN0539_I2C_ADDR, attempts, esp_err_to_name(err));
        diagnose_bus();
        s_online = false;
        s_next_retry_ms = esp_timer_get_time() / 1000 + SEN0539_OFFLINE_RETRY_MS;
        return err;
    }
    if (attempts > 1) {
        ESP_LOGI(TAG, "module answered after %d attempts (%lld ms)", attempts,
                 esp_timer_get_time() / 1000 - start);
    }
    ESP_LOGI(TAG, "module found at 0x%02X", SEN0539_I2C_ADDR);
    s_online = true;               /* before configure(): its flush must not count as "restored" */
    s_reads_ok = calibrate();
    sen0539_get_wake_time(&wake);
    configure(wake);
    return ESP_OK;
}

static void log_poll_stats(int64_t now)
{
#if SEN0539_POLL_STATS_INTERVAL_MS > 0
    if (s_stats.since_ms == 0) {
        s_stats.since_ms = now;
        return;
    }
    if (now - s_stats.since_ms < SEN0539_POLL_STATS_INTERVAL_MS) {
        return;
    }
    if (s_stats.errors == 0) {
        ESP_LOGI(TAG, "poll stats (last %.0f s): %lu reads, 0 errors, %lu command ID(s)%s",
                 (now - s_stats.since_ms) / 1000.0, (unsigned long)s_stats.reads,
                 (unsigned long)s_stats.ids, s_online ? "" : " - OFFLINE");
    } else {
        ESP_LOGW(TAG, "poll stats (last %.0f s): %lu reads, %lu ERRORS (last: %s), %lu command ID(s)%s",
                 (now - s_stats.since_ms) / 1000.0, (unsigned long)s_stats.reads,
                 (unsigned long)s_stats.errors, esp_err_to_name(s_stats.last_err),
                 (unsigned long)s_stats.ids, s_online ? "" : " - OFFLINE");
    }
    uint8_t last = s_stats.last_id;
    memset(&s_stats, 0, sizeof(s_stats));
    s_stats.last_id = last;
    s_stats.since_ms = now;
#endif
}

int64_t sen0539_last_poll_ms(void)
{
    return s_last_poll_ms;
}

uint8_t sen0539_get_cmdid(void)
{
    uint8_t id = 0;
    int64_t now = esp_timer_get_time() / 1000;
    s_last_poll_ms = now;
    log_poll_stats(now);
    if (!s_online && now < s_next_retry_ms) {
        return 0;                  /* offline: retry only every SEN0539_OFFLINE_RETRY_MS */
    }
    esp_err_t err = read_reg(REG_CMDID, &id);
    s_stats.reads++;

    if (err != ESP_OK) {
        s_stats.errors++;
        s_stats.last_err = err;
        /* Single failures are reported too (a failed read can lose a command),
         * at most one line per second. */
        if (s_online) {
            if (now - s_last_err_warn_ms >= 1000) {
                ESP_LOGW(TAG, "CMDID read failed: %s%s", esp_err_to_name(err),
                         s_err_suppressed ? " (more failures suppressed)" : "");
                s_last_err_warn_ms = now;
                s_err_suppressed = 0;
            } else {
                s_err_suppressed++;
            }
        }
        s_err_count++;
        if (s_online && s_err_count >= SEN0539_OFFLINE_AFTER_ERRORS) {
            s_online = false;
            s_last_err_log_ms = now;
            ESP_LOGE(TAG, "CONNECTION LOST (%lu I2C errors in a row, last: %s) - voice control unavailable",
                     (unsigned long)s_err_count, esp_err_to_name(err));
        } else if (!s_online && now - s_last_err_log_ms >= SEN0539_OFFLINE_LOG_INTERVAL_MS) {
            s_last_err_log_ms = now;
            ESP_LOGE(TAG, "still not responding (%s), retrying every %d ms...", esp_err_to_name(err),
                     SEN0539_OFFLINE_RETRY_MS);
            diagnose_bus();
        }
        if (!s_online) {
            s_next_retry_ms = now + SEN0539_OFFLINE_RETRY_MS;
        }
        return 0;
    }

    if (!s_online) {
        ESP_LOGW(TAG, "connection RESTORED after %lu failed reads", (unsigned long)s_err_count);
        s_online = true;
        s_err_count = 0;
        uint8_t wake = 0;
        if (!s_reads_ok) {
            s_reads_ok = calibrate();   /* was absent at boot: never calibrated */
        }
        sen0539_get_wake_time(&wake);
        configure(wake);
        return 0;                 /* drop whatever was latched meanwhile */
    }
    s_err_count = 0;
    if (id != 0) {
        s_stats.ids++;
        s_stats.last_id = id;
#if SEN0539_LOG_RAW_IDS
        ESP_LOGI(TAG, "raw CMDID register = %u", id);
#endif
    }
    return id;
}

bool sen0539_is_online(void)
{
    return s_online;
}

void sen0539_flush(void)
{
    (void)sen0539_get_cmdid();
}

esp_err_t sen0539_set_wake_time(uint8_t seconds)
{
    return write_reg(REG_WAKE_TIME, seconds);
}

esp_err_t sen0539_get_wake_time(uint8_t *seconds)
{
    return read_reg(REG_WAKE_TIME, seconds);
}

esp_err_t sen0539_set_volume(uint8_t level)
{
    return write_reg(REG_SET_VOLUME, level);
}

esp_err_t sen0539_set_mute(bool mute)
{
    return write_reg(REG_SET_MUTE, mute ? 1 : 0);
}

void sen0539_force_sleep(void)
{
#if SEN0539_FORCE_SLEEP_ENABLE
    if (sen0539_set_wake_time(SEN0539_FORCE_SLEEP_WAKE_S) == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(SEN0539_FORCE_SLEEP_HOLD_MS));
        sen0539_set_wake_time(SEN0539_WAKE_TIME_S);
    }
#endif
    sen0539_flush();
}

esp_err_t sen0539_check(void)
{
    uint8_t wake = 0;
    esp_err_t err = sen0539_get_wake_time(&wake);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "check: module answers at 0x%02X, wake time %u s", SEN0539_I2C_ADDR, wake);
    } else {
        ESP_LOGE(TAG, "check: NO ANSWER at 0x%02X (%s)", SEN0539_I2C_ADDR, esp_err_to_name(err));
        diagnose_bus();
    }
    return err;
}
