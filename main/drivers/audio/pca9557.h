/**
 * @file pca9557.h
 * @brief PCA9557 I2C GPIO expander driver for MimiClaw.
 *
 * Call pca9557_init() before es7210_init() to enable power to the ES7210.
 *
 * Hardware: 立创实战派 ESP32-S3
 *   I2C bus: I2C_NUM_1, SCL=GPIO2, SDA=GPIO1
 *   I2C addr: 0x19 (7-bit, A0=A1=A2=GND)
 *
 * Bit usage:
 *   Bit 0: camera power (0=on, 1=off)
 *   Bit 1: audio PA / ES7210 power (0=off, 1=on)  ← ES7210 needs this!
 *   Bit 2: LCD reset
 */
#pragma once

#include <esp_err.h>
#include <stdbool.h>
#include <driver/i2c_master.h>

/**
 * @brief Initialise the PCA9557 GPIO expander.
 *
 * Configures all pins as outputs, powers off the audio codec initially.
 * Call pca9557_init() before es7210_init().
 *
 * @return ESP_OK on success.
 */
esp_err_t pca9557_init(void);

/**
 * @brief Deinitialise the PCA9557 and release I2C bus.
 */
esp_err_t pca9557_deinit(void);

/**
 * @brief Reset the shared I2C bus and recover from stuck state.
 *
 * Deletes ES7210 device, resets bus hardware, reclaims GPIO1/2.
 * Call BEFORE manual SCL wake-up to ensure I2C peripheral releases GPIO2.
 */
esp_err_t pca9557_reset_bus(void);

/**
 * @brief Set a GPIO output bit on the PCA9557.
 * @param bit   Bit number (0-7).
 * @param level 0=LOW, 1=HIGH.
 * @return ESP_OK on success.
 *
 * For ES7210 power: pca9557_set_bit(1, 1) to power on.
 */
esp_err_t pca9557_set_bit(uint8_t bit, uint8_t level);

/**
 * @brief Check if PCA9557 has been initialised.
 */
bool pca9557_is_initialised(void);

/**
 * @brief Send 12 SCL wake-up pulses to the ES7210 ADC.
 *
 * The ES7210 enters deep sleep after power-on or idle.
 * It will NOT respond on I2C until woken with this sequence.
 * Call this BEFORE any ES7210 I2C communication.
 *
 * SCL pin: GPIO2 (must be free from I2C when called).
 */
void pca9557_es7210_scl_wakeup(void);

/**
 * @brief Get the shared I2C bus handle (port 1).
 * Call this from es7210_init() so both PCA9557 and ES7210 use the same bus.
 */
i2c_master_bus_handle_t pca9557_get_bus_handle(void);

/**
 * @brief Scan the I2C bus for all responding devices.
 * Useful for diagnosing hardware issues.
 */
void pca9557_scan_bus(void);
