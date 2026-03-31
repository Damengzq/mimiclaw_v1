/**
 * @file es7210.h
 * @brief ES7210 I2S ADC driver for MimiClaw.
 *
 * Call es7210_init() once before audio_i2s_init() to configure the
 * ES7210 microphone ADC for I2S output.
 *
 * Hardware: 立创实战派 ESP32-S3
 *   I2C bus:  I2C_NUM_1, SCL=GPIO2, SDA=GPIO1 (shared with PCA9557)
 *   I2C addr: 0x41 (7-bit)
 *   Audio:    MIC1 single-ended, 24 kHz, 16-bit Philips I2S
 *
 * @see audio_i2s.c
 */

#pragma once

#include <esp_err.h>
#include <stdbool.h>

/**
 * @brief Initialise the ES7210 ADC via I2C.
 *
 * Must be called BEFORE audio_i2s_init().
 *
 * Effects:
 *   - Acquires I2C1 bus (shared with PCA9557, GPIO2=SCL, GPIO1=SDA)
 *   - Powers up ES7210 ADC
 *   - Configures MIC1 single-ended input, 24 kHz, 16-bit I2S
 *   - Enables microphone bias
 *
 * @return ESP_OK on success.
 */
esp_err_t es7210_init(void);

/**
 * @brief Deinitialise the ES7210 and release I2C bus.
 */
esp_err_t es7210_deinit(void);

/**
 * @brief Check if ES7210 has been initialised.
 */
bool es7210_is_initialised(void);
