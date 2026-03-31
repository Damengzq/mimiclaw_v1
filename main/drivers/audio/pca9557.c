/**
 * @file pca9557.c
 * @brief PCA9557 I2C GPIO expander driver for MimiClaw.
 *
 * The PCA9557 at I2C address 0x19 is used on the 立创实战派 ESP32-S3
 * to control power to the ES8311, camera, and LCD.
 *
 * Bit 0: camera power    (0 = on, 1 = off)
 * Bit 1: audio codec PA/enable
 * Bit 2: LCD reset
 *
 * I2C: I2C_NUM_1, SCL=GPIO2, SDA=GPIO1
 * PCA9557 I2C addr: 0x19 (7-bit, A0=A1=A2=GND)
 *
 * Reference: xiaozhi-esp32 main/boards/lichuang-dev/lichuang_dev_board.cc
 */

#include "pca9557.h"
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <esp_err.h>
#include <driver/i2c_master.h>
#include <driver/gpio.h>
#include <esp_rom_sys.h>

static const char *TAG = "pca9557";

#define PCA9557_ADDR        0x19   /* A0=A1=A2=GND */
#define PCA9557_REG_INPUT   0x00
#define PCA9557_REG_OUTPUT  0x01
#define PCA9557_REG_POLINV  0x02
#define PCA9557_REG_CONFIG  0x03

static i2c_master_bus_handle_t s_bus_handle = NULL;
static i2c_master_dev_handle_t  s_dev_handle = NULL;
static bool                     s_initialised = false;

/* --- Low-level register access --- */

static esp_err_t reg_write(uint8_t reg, uint8_t value)
{
    uint8_t tx_buf[2] = { reg, value };
    esp_err_t err = i2c_master_transmit(s_dev_handle, tx_buf, sizeof(tx_buf), -1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C write R%02X=%02X failed: %s", reg, value, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t reg_read(uint8_t reg, uint8_t *out_value)
{
    return i2c_master_transmit_receive(s_dev_handle, &reg, 1, out_value, 1, -1);
}

/* --- SCL wake-up for ES7210 (must precede ES7210 I2C traffic) --- */

void pca9557_es7210_scl_wakeup(void)
{
    /* ES7210 enters deep sleep after power-on or idle.
     * It requires 12 SCL clock pulses to wake up before I2C communication.
     * SCL = GPIO2, temporarily reconfigured as GPIO output. */
    gpio_num_t scl_pin = GPIO_NUM_2;

    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << scl_pin),
        .mode         = GPIO_MODE_OUTPUT_OD,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    for (int i = 0; i < 12; i++) {
        gpio_set_level(scl_pin, 1);
        esp_rom_delay_us(10);
        gpio_set_level(scl_pin, 0);
        esp_rom_delay_us(10);
    }
    gpio_set_level(scl_pin, 1);
    esp_rom_delay_us(2000);  /* wait 2 ms for ES7210 to fully wake */

    /* Return pin to Hi-Z — I2C driver will reconfigure it */
    gpio_reset_pin(scl_pin);

    ESP_LOGI(TAG, "ES7210 SCL wake-up done (12 pulses)");
}

/* --- Public API --- */

bool pca9557_is_initialised(void)
{
    return s_initialised;
}

esp_err_t pca9557_init(void)
{
    if (s_initialised) {
        ESP_LOGW(TAG, "PCA9557 already initialised");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Initialising PCA9557 on I2C1 (SCL=GPIO2 SDA=GPIO1 addr=0x%02X)", PCA9557_ADDR);

    if (s_bus_handle == NULL) {
        i2c_master_bus_config_t bus_cfg = {
            .i2c_port         = I2C_NUM_1,
            .scl_io_num       = GPIO_NUM_2,
            .sda_io_num       = GPIO_NUM_1,
            .clk_source       = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority     = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus_handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
            return err;
        }
        ESP_LOGI(TAG, "I2C bus 1 created");
    }

    if (s_dev_handle == NULL) {
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address   = PCA9557_ADDR,
            .scl_speed_hz     = 400000,
        };
        esp_err_t err = i2c_master_bus_add_device(s_bus_handle, &dev_cfg, &s_dev_handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2c_master_bus_add_device failed: %s", esp_err_to_name(err));
            return err;
        }
    }

    /* Verify device presence */
    uint8_t input_val = 0;
    esp_err_t err = reg_read(PCA9557_REG_INPUT, &input_val);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PCA9557 not responding");
        return err;
    }
    ESP_LOGI(TAG, "PCA9557 INPUT=0x%02X", input_val);

    /* Configure: bits 0-2 as outputs */
    err = reg_write(PCA9557_REG_CONFIG, 0xF8);
    if (err != ESP_OK) return err;

    /* Initial state: all outputs LOW */
    err = reg_write(PCA9557_REG_OUTPUT, 0x00);
    if (err != ESP_OK) return err;

    vTaskDelay(pdMS_TO_TICKS(10));
    s_initialised = true;
    ESP_LOGI(TAG, "PCA9557 ready");
    return ESP_OK;
}

esp_err_t pca9557_set_bit(uint8_t bit, uint8_t level)
{
    if (!s_initialised || s_dev_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (bit > 7) return ESP_ERR_INVALID_ARG;

    uint8_t current = 0;
    esp_err_t err = reg_read(PCA9557_REG_OUTPUT, &current);
    if (err != ESP_OK) return err;

    uint8_t updated = (current & ~(1 << bit)) | (level << bit);
    if (updated != current) {
        err = reg_write(PCA9557_REG_OUTPUT, updated);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "bit%u<-%u (out=0x%02X)", bit, level, updated);
        }
    }
    return err;
}

i2c_master_bus_handle_t pca9557_get_bus_handle(void)
{
    return s_initialised ? s_bus_handle : NULL;
}

void pca9557_scan_bus(void)
{
    if (!s_initialised || s_bus_handle == NULL) {
        ESP_LOGW(TAG, "PCA9557 not inited");
        return;
    }

    ESP_LOGI(TAG, "I2C bus 1 scan (SCL=GPIO2 SDA=GPIO1)...");
    int found = 0;

    for (uint8_t addr = 1; addr < 127; addr++) {
        /* 300ms per address — ES7210 deep sleep needs time to wake */
        esp_err_t probe_err = i2c_master_probe(s_bus_handle, addr, pdMS_TO_TICKS(300));
        if (probe_err == ESP_OK) {
            const char *name = "unknown";
            if (addr == 0x19) name = "PCA9557 (GPIO expander)";
            else if (addr == 0x18) name = "ES8311 (audio output codec)";
            else if (addr == 0x3C) name = "possible OLED (SSD1306)";
            else if (addr == 0x41) name = "ES7210 (microphone ADC)";
            else if (addr == 0x20 || addr == 0x21 || addr == 0x22 || addr == 0x23) name = "possible ES7210 (alt addr)";
            ESP_LOGI(TAG, "  0x%02X  ←  %s", addr, name);
            found++;
        }
    }

    if (found == 0) {
        ESP_LOGW(TAG, "No I2C devices found! Bus may be stuck (SDA held LOW).");
        ESP_LOGW(TAG, "ES7210 might be in deep sleep — try SCL wake-up pulses.");
    } else {
        ESP_LOGI(TAG, "Scan done: %d device(s)", found);
    }
}

/**
 * @brief Reset the shared I2C bus — delete ES7210 device, reset bus,
 * re-add ES7210.  Use this to recover from a bus stuck state (SDA held LOW
 * by a sleeping ES7210).
 *
 * This properly releases GPIO2 from I2C peripheral control before any
 * manual GPIO operations, matching the lichuang-dev pattern where each
 * I2C device manages its own bus handle.
 */
esp_err_t pca9557_reset_bus(void)
{
    if (s_bus_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "I2C bus reset (releasing GPIO2 for manual SCL wake-up)...");

    /* Delete all devices on the bus — this releases the I2C peripheral's
     * claim on GPIO1/2, allowing manual GPIO drive for SCL wake-up pulses. */
    if (s_dev_handle != NULL) {
        i2c_master_bus_rm_device(s_dev_handle);
        s_dev_handle = NULL;
    }

    /* Reset the I2C1 bus hardware — clears any stuck SDA state */
    esp_err_t err = i2c_master_bus_reset(s_bus_handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "i2c_master_bus_reset: %s", esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "Bus reset done — GPIO1/2 released, bus ready.");
    return ESP_OK;
}

esp_err_t pca9557_deinit(void)
{
    if (!s_initialised) return ESP_OK;
    if (s_dev_handle != NULL) i2c_master_bus_rm_device(s_dev_handle);
    if (s_bus_handle != NULL) i2c_del_master_bus(s_bus_handle);
    s_dev_handle = NULL;
    s_bus_handle = NULL;
    s_initialised = false;
    return ESP_OK;
}
