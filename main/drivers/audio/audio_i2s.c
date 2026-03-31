/**
 * @file audio_i2s.c
 * @brief I2S microphone capture driver implementation.
 *
 * Design:
 *   - I2S0 STD RX mode, ESP32-S3 as I2S master.
 *   - Ping-pong DMA via ESP-IDF driver (internally managed).
 *   - A FreeRTOS task (Core 0) reads PCM samples and prints hex to UART.
 *   - Core 0 is used because audio is real-time; Core 1 runs Agent.
 *
 * References:
 *   - ESP-IDF v5.5: esp_driver_i2s/include/driver/i2s_std.h
 *   - xiaozhi-esp32: main/audio/codecs/es8311_audio_codec.cc
 *     (ES8311 duplex I2S channel creation pattern)
 *   - xiaozhi-esp32: main/boards/lichuang-c3-dev/config.h (board pinout)
 */

#include "audio_i2s.h"
#include "mimi_config.h"

#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <esp_err.h>
#include <driver/i2s_std.h>

static const char *TAG = "audio_i2s";

/* ------------------------------------------------------------------ */
/*  Configuration (overridable before init)                            */
/* ------------------------------------------------------------------ */

/* Default pins — 立创实战派 ESP32-S3 (boards/lichuang-dev).
   I2S master: ESP32-S3 drives MCLK/BCLK/WS, ES7210 ADC provides DIN. */
const audio_i2s_pins_t AUDIO_I2S_DEFAULT_PINS = {
    .mclk = GPIO_NUM_38,
    .bclk = GPIO_NUM_14,
    .ws   = GPIO_NUM_13,
    .din  = GPIO_NUM_12,
};

/* Default recording config: 24 kHz, 16-bit mono
 * ES7210 CH1 mono output lands on the RIGHT I2S slot.
 * mono_channel=0 → RIGHT slot  (matches ES7210 default output)
 * mono_channel=1 → LEFT slot   (some ES7210 boards/configs use this) */
const audio_i2s_config_t AUDIO_I2S_DEFAULT_CONFIG = {
    .sample_rate_hz  = 24000,
    .bits_per_sample = 16,
    .mono_channel    = 1,   /* LEFT slot — try first, may match ES7210 mono output */
    .print_samples   = 8,
};

/* Runtime overrides — only written before init, read-only after */
static audio_i2s_pins_t   g_pins;
static audio_i2s_config_t g_cfg;

/* ------------------------------------------------------------------ */
/*  I2S handle and state                                              */
/* ------------------------------------------------------------------ */

static i2s_chan_handle_t  s_rx_handle = NULL;
static volatile bool       s_initialised = false;
static TaskHandle_t        s_rec_task = NULL;
static audio_ringbuf_t    *s_ringbuf = NULL;

/* ------------------------------------------------------------------ */
/*  Public API                                                         */
/* ------------------------------------------------------------------ */

void audio_i2s_set_pins(const audio_i2s_pins_t *pins)
{
    g_pins = *pins;
}

void audio_i2s_set_config(const audio_i2s_config_t *cfg)
{
    g_cfg = *cfg;
}

bool audio_i2s_is_initialised(void)
{
    return s_initialised;
}

void audio_i2s_get_config(audio_i2s_config_t *cfg)
{
    if (cfg) *cfg = g_cfg;
}

void audio_i2s_attach_ringbuf(audio_ringbuf_t *rb)
{
    s_ringbuf = rb;
    ESP_LOGI(TAG, "Ring buffer %s", rb ? "attached" : "detached");
}

audio_ringbuf_t *audio_i2s_get_ringbuf(void)
{
    return s_ringbuf;
}

esp_err_t audio_i2s_init(void)
{
    if (s_initialised) {
        ESP_LOGW(TAG, "I2S already initialised");
        return ESP_OK;
    }

    g_pins = AUDIO_I2S_DEFAULT_PINS;
    g_cfg  = AUDIO_I2S_DEFAULT_CONFIG;

    /* ----- 1. Allocate I2S0 RX channel (master) ----- */
    i2s_chan_config_t chan_cfg = {
        .id               = I2S_NUM_0,
        .role             = I2S_ROLE_MASTER,
        .dma_desc_num     = 4,
        .dma_frame_num    = 256,
        .auto_clear_after_cb  = true,
        .auto_clear_before_cb = false,
        .intr_priority    = 0,
    };

    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_rx_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel failed: %s", esp_err_to_name(err));
        return err;
    }

    /* ----- 2. Build I2S STD slot config (Philips format) ----- */
    /* ES7210 SDP_INTERFACE=0x25 = Philips, 16-bit, MSB-first, slave.
     * ESP32 I2S STD Philips: ws_width=bits, bit_shift=true, left_align=true.
     * mono_channel=0 → RIGHT slot (ES7210 CH1 mono outputs on right slot). */
    i2s_std_slot_config_t slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
        I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
    slot_cfg.slot_mask = (g_cfg.mono_channel == 1) ? I2S_STD_SLOT_LEFT : I2S_STD_SLOT_RIGHT;

    /* ----- 3. Build I2S STD clock config ----- */
    /* HW_VERSION_2 adds ext_clk_freq_hz field (ignored since we use internal MCLK) */
    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(g_cfg.sample_rate_hz);
    clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    /* bclk_div=8 is set by the macro, safe for master mode */

    /* ----- 4. Build I2S STD GPIO config ----- */
    /* ESP-IDF v5.x auto-routes these through the GPIO matrix.
     * din is the microphone data input. */
    i2s_std_gpio_config_t gpio_cfg = {
        .mclk = g_pins.mclk,
        .bclk = g_pins.bclk,
        .ws   = g_pins.ws,
        .dout = GPIO_NUM_NC,   /* TX only — we only do RX */
        .din  = g_pins.din,
        .invert_flags = {
            .mclk_inv = false,
            .bclk_inv = false,
            .ws_inv   = false,
        },
    };

    /* ----- 5. Assemble full STD config and init ----- */
    i2s_std_config_t std_cfg = {
        .clk_cfg  = clk_cfg,
        .slot_cfg = slot_cfg,
        .gpio_cfg = gpio_cfg,
    };

    err = i2s_channel_init_std_mode(s_rx_handle, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_std_mode failed: %s", esp_err_to_name(err));
        i2s_del_channel(s_rx_handle);
        s_rx_handle = NULL;
        return err;
    }

    err = i2s_channel_enable(s_rx_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_enable failed: %s", esp_err_to_name(err));
        i2s_del_channel(s_rx_handle);
        s_rx_handle = NULL;
        return err;
    }

    s_initialised = true;
    ESP_LOGI(TAG, "I2S0 RX ready: rate=%u Hz, bits=%u, mono_slot=%s",
             g_cfg.sample_rate_hz, g_cfg.bits_per_sample,
             g_cfg.mono_channel ? "LEFT" : "RIGHT");
    ESP_LOGI(TAG, "Pins: MCLK=%d BCLK=%d WS=%d DIN=%d",
             g_pins.mclk, g_pins.bclk, g_pins.ws, g_pins.din);

    return ESP_OK;
}

size_t audio_i2s_read(int16_t *buf, size_t buf_words)
{
    if (!s_initialised || s_rx_handle == NULL) {
        return 0;
    }

    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(s_rx_handle, buf,
                                       buf_words * sizeof(int16_t),
                                       &bytes_read, 0);
    if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
        ESP_LOGW(TAG, "i2s_channel_read: %s", esp_err_to_name(err));
    }

    return bytes_read / sizeof(int16_t);
}

static void audio_i2s_rec_task(void *arg)
{
    (void)arg;

    const uint8_t  print_count = g_cfg.print_samples;
    const uint32_t sample_rate  = g_cfg.sample_rate_hz;

    /* Read batch: ~10 ms of mono audio */
    const size_t batch_words = (sample_rate / 100);

    int16_t *buf = (int16_t *)heap_caps_calloc(batch_words, sizeof(int16_t),
                                                MALLOC_CAP_INTERNAL);
    if (buf == NULL) {
        ESP_LOGE(TAG, "Failed to allocate read buffer");
        s_rec_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    uint32_t total_samples = 0;
    uint32_t batch_count   = 0;
    int16_t  peak_amp     = 0;

    ESP_LOGI(TAG, "Audio recording started (Core %d, printing %u samples/batch)",
             xPortGetCoreID(), print_count);

    while (s_initialised) {
        size_t n = audio_i2s_read(buf, batch_words);

        if (n > 0) {
            total_samples += n;

            /* Find peak amplitude for this batch */
            int16_t batch_peak = 0;
            for (size_t i = 0; i < n; i++) {
                int16_t abs_val = (buf[i] < 0) ? -buf[i] : buf[i];
                if (abs_val > batch_peak) batch_peak = abs_val;
            }
            if (batch_peak > peak_amp) peak_amp = batch_peak;

            /* Print first few samples as hex (helps verify signal integrity) */
            if (print_count > 0) {
                uint8_t limit = (n < print_count) ? n : print_count;
                printf("[audio_i2s] batch=%u samples=%u peak=%d :",
                       (unsigned)batch_count, (unsigned)n, (int)batch_peak);
                for (uint8_t i = 0; i < limit; i++) {
                    printf(" %04X", (uint16_t)buf[i]);
                }
                if (n > print_count) {
                    printf(" ..(%u more)", (unsigned)(n - print_count));
                }
                printf("\n");
            }

            /* Push to ring buffer (SPSC — safe, producer only touches write_idx) */
            if (s_ringbuf != NULL) {
                size_t pushed = audio_ringbuf_push(s_ringbuf, buf, n);
                if (pushed < n) {
                    ESP_LOGW(TAG, "Ring buffer overflow: dropped %u samples",
                             (unsigned)(n - pushed));
                }
            }
        }

        batch_count++;

        /* After 1 second of audio, print summary */
        if (total_samples >= sample_rate) {
            printf("[audio_i2s] === 1s summary: total=%u peak_amp=%d / 32767 (%.1f%% of full scale) ===\n",
                   (unsigned)total_samples, (int)peak_amp,
                   (float)peak_amp * 100.0f / 32767.0f);
            total_samples = 0;
            peak_amp = 0;
            batch_count = 0;
        }

        /* 10 ms delay → 100 reads/sec, low latency, low CPU */
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    free(buf);
    s_rec_task = NULL;
    ESP_LOGI(TAG, "Audio recording task exited");
    vTaskDelete(NULL);
}

esp_err_t audio_i2s_start_recording(uint8_t print_count)
{
    if (!s_initialised) {
        ESP_LOGE(TAG, "I2S not initialised — call audio_i2s_init() first");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_rec_task != NULL) {
        ESP_LOGW(TAG, "Recording already running");
        return ESP_OK;
    }

    g_cfg.print_samples = print_count;

    BaseType_t res = xTaskCreatePinnedToCore(
        audio_i2s_rec_task,
        "audio_i2s_rec",
        4096,         /* stack size (bytes) */
        NULL,         /* args */
        5,            /* priority */
        &s_rec_task,
        0             /* Core 0 — real-time I/O core */
    );

    if (res != pdPASS) {
        ESP_LOGE(TAG, "Failed to create recording task");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Recording task started on Core 0");
    return ESP_OK;
}

esp_err_t audio_i2s_stop_recording(void)
{
    if (s_rec_task != NULL) {
        vTaskDelete(s_rec_task);
        s_rec_task = NULL;
        ESP_LOGI(TAG, "Recording task stopped");
    }
    return ESP_OK;
}

esp_err_t audio_i2s_deinit(void)
{
    audio_i2s_stop_recording();

    if (s_rx_handle != NULL) {
        i2s_channel_disable(s_rx_handle);
        i2s_del_channel(s_rx_handle);
        s_rx_handle = NULL;
    }

    s_initialised = false;
    ESP_LOGI(TAG, "I2S deinitialised");
    return ESP_OK;
}
