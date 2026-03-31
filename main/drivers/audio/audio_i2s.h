/**
 * @file audio_i2s.h
 * @brief I2S microphone capture driver for MimiClaw.
 *
 * Phase 1 goal: validate I2S hardware + DMA + microphone by printing
 * raw PCM samples to serial.
 *
 * Pin defaults — 立创实战派 ESP32-S3 (boards/lichuang-dev):
 *   MCLK  = GPIO38
 *   BCLK  = GPIO14
 *   WS    = GPIO13
 *   DIN   = GPIO12
 *
 * Sample rate: 24000 Hz, 16-bit mono.
 * I2S format: Philips STD, mono left slot (ES7210 ADC output).
 *
 * Override by calling audio_i2s_set_pins() / audio_i2s_set_config()
 * before audio_i2s_init().
 *
 * Reference: xiaozhi-esp32/main/boards/lichuang-dev/config.h
 */

#pragma once

#include <stdint.h>
#include <driver/gpio.h>
#include <driver/i2s_std.h>
#include "audio_ringbuf.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * I2S pin configuration.
 * All pins go through the GPIO matrix on ESP32-S3 (no direct-connect).
 * Set mclk to GPIO_NUM_NC if your mic/codec does not need MCLK.
 */
typedef struct {
    gpio_num_t mclk;   /**< Master clock output (GPIO_NUM_NC = not used) */
    gpio_num_t bclk;   /**< Bit clock (BCLK)                          */
    gpio_num_t ws;     /**< Word select (L/R channel)                 */
    gpio_num_t din;    /**< Data input from microphone                 */
} audio_i2s_pins_t;

/**
 * Recording configuration.
 */
typedef struct {
    uint32_t sample_rate_hz;  /**< Sampling rate (default: 24000) */
    uint8_t  bits_per_sample; /**< Bits per sample (default: 16)   */
    uint8_t  mono_channel;    /**< 0=right, 1=left (default: 1)     */
    uint8_t  print_samples;   /**< How many samples to print (0=off) */
} audio_i2s_config_t;

/**
 * @brief Get the current I2S recording configuration.
 *        Allows CLI / other modules to inspect current settings.
 */
void audio_i2s_get_config(audio_i2s_config_t *cfg);

/** Default pins — 立创实战派 ESP32-S3 (boards/lichuang-dev) */
extern const audio_i2s_pins_t AUDIO_I2S_DEFAULT_PINS;

/** Default recording config: 24 kHz, 16-bit mono */
extern const audio_i2s_config_t AUDIO_I2S_DEFAULT_CONFIG;

/**
 * @brief Override default pins before calling audio_i2s_init().
 *        Call once before init, or before each init.
 */
void audio_i2s_set_pins(const audio_i2s_pins_t *pins);

/**
 * @brief Override default recording config before calling audio_i2s_init().
 */
void audio_i2s_set_config(const audio_i2s_config_t *cfg);

/**
 * @brief Initialise I2S RX channel for microphone capture.
 *
 * Creates the I2S0 STD RX channel, installs DMA buffers (ping-pong),
 * and starts receiving immediately.
 *
 * @return ESP_OK on success, esp_err_t on failure.
 */
esp_err_t audio_i2s_init(void);

/**
 * @brief Start the audio recording task.
 *
 * Creates a FreeRTOS task on Core 0 that continuously reads PCM
 * samples from I2S and prints the first N samples as hex to UART.
 * Task name: "audio_i2s_rec".
 *
 * @param print_count Number of samples to print per read batch (0 = silent).
 * @return ESP_OK on success.
 */
esp_err_t audio_i2s_start_recording(uint8_t print_count);

/**
 * @brief Stop the recording task and uninstall the I2S channel.
 * @return ESP_OK on success.
 */
esp_err_t audio_i2s_stop_recording(void);

/**
 * @brief Read raw PCM samples from the I2S DMA buffer.
 *
 * Non-blocking: returns immediately with whatever is available (0 = no data).
 *
 * @param buf       Destination buffer (16-bit samples).
 * @param buf_words Maximum number of 16-bit words to read.
 * @return          Number of words actually read.
 */
size_t audio_i2s_read(int16_t *buf, size_t buf_words);

/**
 * @brief Check if the I2S driver is currently initialised.
 */
bool audio_i2s_is_initialised(void);

/**
 * @brief Deinitialise I2S driver and free resources.
 */
esp_err_t audio_i2s_deinit(void);

/**
 * @brief Attach a ring buffer to receive PCM samples.
 *
 * The recording task will push every captured batch to this buffer.
 * A single ring buffer can be shared with multiple consumers (Agent, VAD, etc.).
 * Safe to call before or after audio_i2s_start_recording().
 *
 * @param rb  Ring buffer created with audio_ringbuf_create().
 *            Pass NULL to detach.
 */
void audio_i2s_attach_ringbuf(audio_ringbuf_t *rb);

/**
 * @brief Get the currently attached ring buffer handle.
 */
audio_ringbuf_t *audio_i2s_get_ringbuf(void);

#ifdef __cplusplus
}
#endif
