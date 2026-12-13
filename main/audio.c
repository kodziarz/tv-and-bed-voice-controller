#include "audio.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "app_config.h"
#include "driver/i2s_std.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdmmc_cmd.h"

static const char *TAG = "audio";

#define I2S_DMA_DESC        6
#define I2S_DMA_FRAMES      240
#define IN_BUF_SAMPLES      1024

static i2s_chan_handle_t s_tx;
static SemaphoreHandle_t s_mutex;
static bool s_sd_ok;
static bool s_spi_ready;
static sdmmc_card_t *s_card;
static uint32_t s_rate;

static int16_t s_in[IN_BUF_SAMPLES];
static int16_t s_out[IN_BUF_SAMPLES * 2];     /* mono is expanded to stereo */

typedef struct {
    uint16_t channels;
    uint32_t rate;
    uint32_t data_size;
} wav_info_t;

static esp_err_t sd_mount(void)
{
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;                    /* VSPI */
    host.max_freq_khz = SD_SPI_FREQ_KHZ;

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_SD_MOSI,
        .miso_io_num = PIN_SD_MISO,
        .sclk_io_num = PIN_SD_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4000,
    };
    esp_err_t err;
    if (!s_spi_ready) {
        err = spi_bus_initialize(host.slot, &bus, SDSPI_DEFAULT_DMA);
        if (err != ESP_OK) {
            return err;
        }
        s_spi_ready = true;
    }
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = PIN_SD_CS;
    slot.host_id = host.slot;

    esp_vfs_fat_sdmmc_mount_config_t mount = {
        .format_if_mount_failed = false,
        .max_files = 2,
        .allocation_unit_size = 16 * 1024,
    };
    err = esp_vfs_fat_sdspi_mount(SD_MOUNT_POINT, &host, &slot, &mount, &s_card);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "SD card mounted at %s: \"%s\", %llu MB, %lu kHz",
                 SD_MOUNT_POINT, s_card->cid.name,
                 ((uint64_t)s_card->csd.capacity * s_card->csd.sector_size) / (1024 * 1024),
                 (unsigned long)s_card->real_freq_khz);
    }
    return err;
}

static esp_err_t i2s_setup(void)
{
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    cc.dma_desc_num = I2S_DMA_DESC;
    cc.dma_frame_num = I2S_DMA_FRAMES;
    esp_err_t err = i2s_new_channel(&cc, &s_tx, NULL);
    if (err != ESP_OK) {
        return err;
    }
    s_rate = 16000;
    i2s_std_config_t sc = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        /* Always stereo: mono files are duplicated in software, the
         * MAX98357A outputs (L+R)/2. */
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = PIN_I2S_BCLK,
            .ws = PIN_I2S_LRC,
            .dout = PIN_I2S_DIN,
            .din = I2S_GPIO_UNUSED,
        },
    };
    return i2s_channel_init_std_mode(s_tx, &sc);
}

esp_err_t audio_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(i2s_setup());

    ESP_LOGI(TAG, "I2S ready: BCLK GPIO%d, LRC GPIO%d, DIN GPIO%d", PIN_I2S_BCLK, PIN_I2S_LRC, PIN_I2S_DIN);

    esp_err_t err = sd_mount();
    s_sd_ok = (err == ESP_OK);
    if (!s_sd_ok) {
        ESP_LOGE(TAG, "SD card mount FAILED (%s) - prompts disabled. Check: card inserted, "
                 "FAT32, CS=GPIO%d SCK=GPIO%d MISO=GPIO%d MOSI=GPIO%d, 3V3/GND",
                 esp_err_to_name(err), PIN_SD_CS, PIN_SD_SCK, PIN_SD_MISO, PIN_SD_MOSI);
    }
    return err;
}

static bool wav_parse(FILE *f, wav_info_t *wi)
{
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) {
        return false;
    }
    bool have_fmt = false;
    for (;;) {
        uint8_t ch[8];
        if (fread(ch, 1, 8, f) != 8) {
            return false;
        }
        uint32_t size;
        memcpy(&size, ch + 4, 4);
        if (!memcmp(ch, "fmt ", 4)) {
            uint8_t fmt[16];
            if (size < 16 || fread(fmt, 1, 16, f) != 16) {
                return false;
            }
            uint16_t format, bits;
            memcpy(&format, fmt, 2);
            memcpy(&wi->channels, fmt + 2, 2);
            memcpy(&wi->rate, fmt + 4, 4);
            memcpy(&bits, fmt + 14, 2);
            if ((format != 1 && format != 0xFFFE) || bits != 16 ||
                wi->channels < 1 || wi->channels > 2) {
                ESP_LOGE(TAG, "unsupported WAV (format %u, %u bit, %u ch) - need 16-bit PCM",
                         format, bits, wi->channels);
                return false;
            }
            have_fmt = true;
            size -= 16;
        } else if (!memcmp(ch, "data", 4)) {
            wi->data_size = size;
            return have_fmt;
        }
        if (fseek(f, size + (size & 1), SEEK_CUR) != 0) {
            return false;
        }
    }
}

static void write_silence(size_t bytes)
{
    memset(s_out, 0, sizeof(s_out));
    while (bytes > 0) {
        size_t n = bytes < sizeof(s_out) ? bytes : sizeof(s_out);
        size_t written;
        i2s_channel_write(s_tx, s_out, n, &written, portMAX_DELAY);
        bytes -= n;
    }
}

static inline int16_t scale(int16_t v)
{
    return (int16_t)((int32_t)v * AUDIO_VOLUME_PERCENT / 100);
}

bool audio_sd_ok(void)
{
    return s_sd_ok;
}

/* Is the card still answering? Logs changes. */
static bool sd_alive(void)
{
    static bool last_ok = true;
    bool ok = sdmmc_get_status(s_card) == ESP_OK;
    if (!ok && last_ok) {
        ESP_LOGE(TAG, "SD card NOT RESPONDING (removed or connection lost) - prompts silent");
    } else if (ok && !last_ok) {
        ESP_LOGW(TAG, "SD card responding again");
    }
    last_ok = ok;
    return ok;
}

bool audio_check_prompt(const char *path)
{
    if (!s_sd_ok) {
        return false;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGW(TAG, "  MISSING  %s", path);
        return false;
    }
    wav_info_t wi = {0};
    bool ok = wav_parse(f, &wi);
    fclose(f);
    if (ok) {
        ESP_LOGI(TAG, "  ok       %s (%lu Hz, %s, %.1f s)", path, (unsigned long)wi.rate,
                 wi.channels == 1 ? "mono" : "stereo",
                 (double)wi.data_size / (wi.rate * wi.channels * 2));
    } else {
        ESP_LOGE(TAG, "  INVALID  %s (needs 16-bit PCM WAV)", path);
    }
    return ok;
}

#define TONE_RATE       16000
#define TONE_FADE_MS    15          /* fade in/out: no clicks */

void audio_play_tones(const audio_tone_t *tones, size_t count, int level_pct)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_rate != TONE_RATE) {
        i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(TONE_RATE);
        i2s_channel_reconfig_std_clock(s_tx, &clk);
        s_rate = TONE_RATE;
    }
    i2s_channel_enable(s_tx);
    write_silence(I2S_DMA_FRAMES * 4);              /* settle amplifier */

    /* Peak well below full scale: a pure sine stays clean on the
     * MAX98357A + 1 W speaker. */
    const float amp = 32767.0f * level_pct / 100.0f * AUDIO_VOLUME_PERCENT / 100.0f;
    const int fade = TONE_RATE * TONE_FADE_MS / 1000;

    for (size_t t = 0; t < count; t++) {
        const int total = TONE_RATE * tones[t].ms / 1000;
        const float step = 2.0f * (float)M_PI * tones[t].freq_hz / TONE_RATE;
        float phase = 0;
        int done = 0;
        while (done < total) {
            int frames = total - done < IN_BUF_SAMPLES ? total - done : IN_BUF_SAMPLES;
            for (int i = 0; i < frames; i++) {
                int n = done + i;
                float env = 1.0f;
                if (n < fade) {
                    env = (float)n / fade;
                } else if (n > total - fade) {
                    env = (float)(total - n) / fade;
                }
                int16_t v = tones[t].freq_hz > 0 ? (int16_t)(amp * env * sinf(phase)) : 0;
                phase += step;
                if (phase > 2.0f * (float)M_PI) {
                    phase -= 2.0f * (float)M_PI;
                }
                s_out[2 * i] = s_out[2 * i + 1] = v;
            }
            size_t written;
            i2s_channel_write(s_tx, s_out, frames * 4, &written, portMAX_DELAY);
            done += frames;
        }
    }
    write_silence(I2S_DMA_DESC * I2S_DMA_FRAMES * 4);
    i2s_channel_disable(s_tx);
    xSemaphoreGive(s_mutex);
}

void audio_beep(int freq_hz, int ms)
{
    audio_tone_t t = { freq_hz, ms };
    audio_play_tones(&t, 1, 40);
}

bool audio_sd_check(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool ok = false;
    if (s_sd_ok && sdmmc_get_status(s_card) == ESP_OK) {
        ok = true;
    } else {
        if (s_sd_ok) {
            ESP_LOGW(TAG, "SD card not responding - re-mounting");
            esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, s_card);
            s_sd_ok = false;
        } else {
            ESP_LOGI(TAG, "SD card not mounted - trying to mount");
        }
        esp_err_t err = sd_mount();
        s_sd_ok = ok = (err == ESP_OK);
        if (!ok) {
            ESP_LOGE(TAG, "SD card mount failed: %s", esp_err_to_name(err));
        }
    }
    xSemaphoreGive(s_mutex);
    return ok;
}

bool audio_play(const char *path)
{
    if (!s_sd_ok) {
        ESP_LOGW(TAG, "(no SD card) cannot play %s", path);
        return false;
    }
    if (!sd_alive()) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    bool ok = false;
    FILE *f = fopen(path, "rb");
    wav_info_t wi = {0};
    if (!f) {
        ESP_LOGW(TAG, "prompt file missing: %s", path);
    } else if (!wav_parse(f, &wi)) {
        ESP_LOGE(TAG, "bad WAV file %s", path);
    } else {
        ESP_LOGI(TAG, "playing %s (%.1f s)", path,
                 (double)wi.data_size / (wi.rate * wi.channels * 2));
        if (wi.rate != s_rate) {
            i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(wi.rate);
            i2s_channel_reconfig_std_clock(s_tx, &clk);
            s_rate = wi.rate;
        }
        i2s_channel_enable(s_tx);

        const size_t frame_bytes = wi.channels * sizeof(int16_t);
        uint32_t remaining = wi.data_size;
        while (remaining >= frame_bytes) {
            size_t want = remaining < sizeof(s_in) ? remaining : sizeof(s_in);
            want -= want % frame_bytes;
            size_t got = fread(s_in, 1, want, f);
            got -= got % frame_bytes;
            if (got == 0) {
                break;
            }
            size_t frames = got / frame_bytes;
            for (size_t i = 0; i < frames; i++) {
                int16_t l = s_in[i * wi.channels];
                int16_t r = wi.channels == 2 ? s_in[i * 2 + 1] : l;
                s_out[2 * i] = scale(l);
                s_out[2 * i + 1] = scale(r);
            }
            size_t written;
            i2s_channel_write(s_tx, s_out, frames * 4, &written, portMAX_DELAY);
            remaining -= got;
        }
        /* Push the tail of the prompt out of the DMA buffers. */
        write_silence(I2S_DMA_DESC * I2S_DMA_FRAMES * 4);
        i2s_channel_disable(s_tx);
        ok = true;
    }
    if (f) {
        fclose(f);
    }
    xSemaphoreGive(s_mutex);
    return ok;
}
