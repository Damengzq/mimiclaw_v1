/**
 * @file es7210.c
 * @brief ES7210 I2S ADC driver for MimiClaw.
 *
 * ES7210 is a 4-channel I2S-output ADC on the 立创实战派 ESP32-S3 board.
 * It MUST be configured via I2C before outputting any audio data.
 *
 * I2C: shared bus with PCA9557 (I2C_NUM_1, SCL=GPIO2, SDA=GPIO1)
 * ES7210 addr: 0x41 (7-bit)
 *
 * Reference: xiaozhi-esp32 managed_components/espressif__esp_codec_dev/
 *            device/es7210/es7210.c  (official Espressif ES7210 driver)
 *
 * ES7210 Register Map (from espressif__esp_codec_dev es7210_reg.h):
 *   0x00: RESET
 *   0x01: CLOCK_OFF
 *   0x02: MAINCLK
 *   0x03: MASTER_CLK
 *   0x04: LRCK_DIVH
 *   0x05: LRCK_DIVL
 *   0x06: POWER_DOWN
 *   0x07: OSR
 *   0x08: MODE_CONFIG
 *   0x09: TIME_CONTROL0
 *   0x0A: TIME_CONTROL1
 *   0x11: SDP_INTERFACE1  ← I2S format register
 *   0x12: SDP_INTERFACE2
 *   0x20-0x23: HPF filters
 *   0x40: ANALOG
 *   0x41: MIC12_BIAS
 *   0x42: MIC34_BIAS
 *   0x43: MIC1_GAIN
 *   0x44: MIC2_GAIN
 *   0x45: MIC3_GAIN
 *   0x46: MIC4_GAIN
 *   0x47: MIC1_POWER
 *   0x48: MIC2_POWER
 *   0x49: MIC3_POWER
 *   0x4A: MIC4_POWER
 *   0x4B: MIC12_POWER
 *   0x4C: MIC34_POWER
 */

#include "es7210.h"
#include "pca9557.h"
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <esp_err.h>
#include <driver/i2c_master.h>
#include <driver/gpio.h>
#include <esp_rom_sys.h>

static const char *TAG = "es7210";

/* ES7210 7-bit I2C address */
#define ES7210_I2C_ADDR  0x41

/* ES7210 Register Addresses (official espressif__esp_codec_dev register map) */
#define ES7210_REG_RESET           0x00
#define ES7210_REG_CLOCK_OFF        0x01
#define ES7210_REG_MAINCLK         0x02
#define ES7210_REG_MASTER_CLK      0x03
#define ES7210_REG_LRCK_DIVH       0x04
#define ES7210_REG_LRCK_DIVL      0x05
#define ES7210_REG_POWER_DOWN      0x06
#define ES7210_REG_OSR             0x07
#define ES7210_REG_MODE_CONFIG     0x08
#define ES7210_REG_TIME_CONTROL0   0x09
#define ES7210_REG_TIME_CONTROL1   0x0A
#define ES7210_REG_SDP_INTERFACE1 0x11   /* ← I2S FORMAT register */
#define ES7210_REG_SDP_INTERFACE2 0x12
#define ES7210_REG_ADC34_HPF2      0x20
#define ES7210_REG_ADC34_HPF1     0x21
#define ES7210_REG_ADC12_HPF1     0x22
#define ES7210_REG_ADC12_HPF2     0x23
#define ES7210_REG_ANALOG          0x40
#define ES7210_REG_MIC12_BIAS      0x41
#define ES7210_REG_MIC34_BIAS      0x42
#define ES7210_REG_MIC1_GAIN       0x43
#define ES7210_REG_MIC2_GAIN       0x44
#define ES7210_REG_MIC3_GAIN       0x45
#define ES7210_REG_MIC4_GAIN       0x46
#define ES7210_REG_MIC1_POWER      0x47
#define ES7210_REG_MIC2_POWER      0x48
#define ES7210_REG_MIC3_POWER      0x49
#define ES7210_REG_MIC4_POWER      0x4A
#define ES7210_REG_MIC12_POWER     0x4B
#define ES7210_REG_MIC34_POWER    0x4C

/* Internal state */
static i2c_master_bus_handle_t s_i2c_bus_handle = NULL;
static i2c_master_dev_handle_t s_es7210_handle = NULL;
static bool                      s_initialised = false;

/* --- Low-level I2C register access --- */

static esp_err_t reg_write(uint8_t reg, uint8_t value)
{
    uint8_t tx_buf[2] = { reg, value };
    esp_err_t err = i2c_master_transmit(s_es7210_handle, tx_buf, sizeof(tx_buf), pdMS_TO_TICKS(200));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C write R%02X=%02X failed: %s", reg, value, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t reg_read(uint8_t reg, uint8_t *out_value)
{
    esp_err_t err = i2c_master_transmit_receive(s_es7210_handle, &reg, 1, out_value, 1, pdMS_TO_TICKS(500));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "I2C read R%02X: %s", reg, esp_err_to_name(err));
    }
    return err;
}

/* Read-modify-write: update specific bits in a register.
 * Mirrors xiaozhi-esp32 es7210_update_reg_bit(). */
static esp_err_t reg_update_bit(uint8_t reg, uint8_t mask, uint8_t value)
{
    uint8_t cur = 0;
    esp_err_t err = reg_read(reg, &cur);
    if (err != ESP_OK) return err;
    uint8_t updated = (cur & ~mask) | (mask & value);
    return reg_write(reg, updated);
}

/* --- SCL wake-up (must run BEFORE I2C bus is created) --- */

static void es7210_scl_wakeup_gpio_only(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << GPIO_NUM_2),
        .mode         = GPIO_MODE_OUTPUT_OD,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    for (int i = 0; i < 12; i++) {
        gpio_set_level(GPIO_NUM_2, 1);
        esp_rom_delay_us(10);
        gpio_set_level(GPIO_NUM_2, 0);
        esp_rom_delay_us(10);
    }
    gpio_set_level(GPIO_NUM_2, 1);
    esp_rom_delay_us(2000);
    ESP_LOGI(TAG, "ES7210 wake-up: 12 SCL pulses sent");
}

/* --- ES7210 register initialization sequence --- */
/*
 * Based on official espressif__esp_codec_dev es7210.c initialization.
 * Configures ES7210 for:
 *   - Single-ended MIC1 input
 *   - 24000 Hz sample rate
 *   - 16-bit Philips I2S output
 *   - Slave mode (ESP32 is I2S master)
 */
static esp_err_t es7210_init_sequence(void)
{
    esp_err_t err;

    /* 1. RESET — reset all registers */
    err = reg_write(ES7210_REG_RESET, 0xFF);
    if (err != ESP_OK) return err;
    err = reg_write(ES7210_REG_RESET, 0x41);  /* exit reset, keep config */
    if (err != ESP_OK) return err;

    /* 2. CLOCK_OFF — turn off all ADC clocks initially */
    err = reg_write(ES7210_REG_CLOCK_OFF, 0x3F);
    if (err != ESP_OK) return err;

    /* 3. Time control — chip state cycle and power on state cycle */
    err = reg_write(ES7210_REG_TIME_CONTROL0, 0x30);
    if (err != ESP_OK) return err;
    err = reg_write(ES7210_REG_TIME_CONTROL1, 0x30);
    if (err != ESP_OK) return err;

    /* 4. HPF filters (high-pass filter for each ADC channel) */
    err = reg_write(ES7210_REG_ADC12_HPF2, 0x2A);
    if (err != ESP_OK) return err;
    err = reg_write(ES7210_REG_ADC12_HPF1, 0x0A);
    if (err != ESP_OK) return err;
    err = reg_write(ES7210_REG_ADC34_HPF2, 0x0A);
    if (err != ESP_OK) return err;
    err = reg_write(ES7210_REG_ADC34_HPF1, 0x2A);
    if (err != ESP_OK) return err;

    /* 5. MODE_CONFIG — SLAVE mode (bit 0 = 0), other bits default */
    err = reg_write(ES7210_REG_MODE_CONFIG, 0x00);
    if (err != ESP_OK) return err;

    /* 6. ANALOG — power on, vdda=3.3V, VMID=5KΩ */
    err = reg_write(ES7210_REG_ANALOG, 0x43);
    if (err != ESP_OK) return err;

    /* 7. MIC bias — 2.87V for MIC1 and MIC2 */
    err = reg_write(ES7210_REG_MIC12_BIAS, 0x70);
    if (err != ESP_OK) return err;
    err = reg_write(ES7210_REG_MIC34_BIAS, 0x70);
    if (err != ESP_OK) return err;

    /* 8. OSR — oversampling ratio */
    err = reg_write(ES7210_REG_OSR, 0x20);
    if (err != ESP_OK) return err;

    /* 9. MAINCLK — dll bypass, clk div = 1 */
    err = reg_write(ES7210_REG_MAINCLK, 0xC1);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(10));

    /* 10. Enable MIC1: power on, PGA on, clock on */
    /* MIC12_POWER (0x4B): power on ADC1+2 */
    err = reg_write(ES7210_REG_MIC12_POWER, 0x00);
    if (err != ESP_OK) return err;
    /* MIC1_POWER (0x47): power on MIC1 */
    err = reg_write(ES7210_REG_MIC1_POWER, 0x08);
    if (err != ESP_OK) return err;
    /* CLOCK_OFF: enable ADC1 clock (bits 0,1 = 0 means ON) */
    err = reg_write(ES7210_REG_CLOCK_OFF, 0x00);
    if (err != ESP_OK) return err;

    /* 11. SDP_INTERFACE1 — I2S format, 16-bit
     * From espressif driver:
     *   Format (bits 1:0): 00 = I2S/Philips
     *   Word length (bits 7:5): 011 = 16-bit
     *   value = 0x60 (format 00 | wordlen 011) */
    err = reg_write(ES7210_REG_SDP_INTERFACE1, 0x60);
    if (err != ESP_OK) return err;

    /* 12. SDP_INTERFACE2 — non-TDM mode */
    err = reg_write(ES7210_REG_SDP_INTERFACE2, 0x00);
    if (err != ESP_OK) return err;

    /* 13. Sample rate: LRCK_DIVH + LRCK_DIVL
     * For 24kHz with MCLK=6.144MHz: lrck = 24000, mclk/lrck = 256
     * reg04 = high byte of (mclk/lrck - 1) = 0x00  (256/256 - 1 = 0)
     * reg05 = low byte  of (mclk/lrck - 1) = 0xFF (256 - 1 = 255 = 0xFF) */
    err = reg_write(ES7210_REG_LRCK_DIVH, 0x00);
    if (err != ESP_OK) return err;
    err = reg_write(ES7210_REG_LRCK_DIVL, 0xFF);
    if (err != ESP_OK) return err;

    /* 14. Reset again to apply all settings */
    err = reg_write(ES7210_REG_RESET, 0x71);
    if (err != ESP_OK) return err;
    err = reg_write(ES7210_REG_RESET, 0x41);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(20));

    /* 15. MIC1_GAIN — set 30 dB preamp gain AFTER reset (reset clears registers)
     * bit4=1 (preamp enable), lower4=0x0A=index 10=GAIN_30DB (30 dB)
     * Matches xiaozhi-esp32 box_audio_codec.cc input_gain_=30
     * Use read-modify-write: set preamp bit first, then gain nibble */
    err = reg_update_bit(ES7210_REG_MIC1_GAIN, 0x10, 0x10);   /* enable preamp */
    if (err != ESP_OK) return err;
    err = reg_update_bit(ES7210_REG_MIC1_GAIN, 0x0F, 0x0A);   /* 30 dB = index 10 */
    if (err != ESP_OK) return err;

    /* 16. Verify: read back key registers */
    ESP_LOGI(TAG, "ES7210 register dump:");
    uint8_t val = 0;
    #define DUMP(r) do { err = reg_read(r, &val); if (err == ESP_OK) ESP_LOGI(TAG, "  R%02X=%02X", r, val); } while(0)
    DUMP(ES7210_REG_RESET);
    DUMP(ES7210_REG_SDP_INTERFACE1);
    DUMP(ES7210_REG_SDP_INTERFACE2);
    DUMP(ES7210_REG_LRCK_DIVH);
    DUMP(ES7210_REG_LRCK_DIVL);
    DUMP(ES7210_REG_OSR);
    DUMP(ES7210_REG_ANALOG);
    DUMP(ES7210_REG_MIC1_POWER);
    DUMP(ES7210_REG_MIC1_GAIN);
    #undef DUMP

    ESP_LOGI(TAG, "ES7210 init sequence done");
    return ESP_OK;
}

/* --- Public API --- */

bool es7210_is_initialised(void)
{
    return s_initialised;
}

esp_err_t es7210_init(void)
{
    if (s_initialised) {
        ESP_LOGW(TAG, "ES7210 already initialised");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Initialising ES7210 (addr=0x%02X)", ES7210_I2C_ADDR);

    /* Step 1: Ensure PCA9557 bus is available */
    if (!pca9557_is_initialised()) {
        ESP_LOGI(TAG, "PCA9557 not inited — initialising now...");
        esp_err_t pre_err = pca9557_init();
        if (pre_err != ESP_OK) {
            ESP_LOGE(TAG, "PCA9557 init failed: %s", esp_err_to_name(pre_err));
            return pre_err;
        }
    }

    i2c_master_bus_handle_t shared_bus = pca9557_get_bus_handle();
    if (shared_bus == NULL) {
        ESP_LOGE(TAG, "Shared I2C bus not available");
        return ESP_ERR_INVALID_STATE;
    }
    s_i2c_bus_handle = shared_bus;

    /* Step 2: Add ES7210 device to the bus */
    if (s_es7210_handle == NULL) {
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address   = ES7210_I2C_ADDR,
            .scl_speed_hz   = 400000,
        };
        esp_err_t err = i2c_master_bus_add_device(s_i2c_bus_handle, &dev_cfg, &s_es7210_handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2c_master_bus_add_device failed: %s", esp_err_to_name(err));
            return err;
        }
        ESP_LOGI(TAG, "ES7210 device added to bus at 0x%02X", ES7210_I2C_ADDR);
    }

    /* Step 3: Probe ES7210 */
    ESP_LOGI(TAG, "Probing ES7210 at 0x%02X...", ES7210_I2C_ADDR);
    esp_err_t probe_err = i2c_master_probe(s_i2c_bus_handle, ES7210_I2C_ADDR, pdMS_TO_TICKS(200));
    if (probe_err != ESP_OK) {
        ESP_LOGW(TAG, "ES7210 probe failed: %s — attempting SCL wake-up...",
                 esp_err_to_name(probe_err));
        if (s_es7210_handle != NULL) {
            i2c_master_bus_rm_device(s_es7210_handle);
            s_es7210_handle = NULL;
        }
        es7210_scl_wakeup_gpio_only();
        vTaskDelay(pdMS_TO_TICKS(5));
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address   = ES7210_I2C_ADDR,
            .scl_speed_hz   = 400000,
        };
        probe_err = i2c_master_bus_add_device(s_i2c_bus_handle, &dev_cfg, &s_es7210_handle);
        if (probe_err != ESP_OK) {
            ESP_LOGE(TAG, "ES7210 re-add failed: %s", esp_err_to_name(probe_err));
            return probe_err;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
        probe_err = i2c_master_probe(s_i2c_bus_handle, ES7210_I2C_ADDR, pdMS_TO_TICKS(200));
        if (probe_err != ESP_OK) {
            ESP_LOGE(TAG, "ES7210 still not responding after wake-up: %s",
                     esp_err_to_name(probe_err));
            return probe_err;
        }
    }
    ESP_LOGI(TAG, "ES7210 probe OK");

    /* Step 4: Verify communication with a register read */
    uint8_t chip_id = 0;
    esp_err_t err = reg_read(ES7210_REG_RESET, &chip_id);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ES7210 RESET read failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "ES7210 RESET=0x%02X", chip_id);

    /* Step 5: Run init sequence */
    err = es7210_init_sequence();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ES7210 init sequence failed: %s", esp_err_to_name(err));
        return err;
    }

    s_initialised = true;
    ESP_LOGI(TAG, "ES7210 ready (MIC1 mono, 24kHz, Philips I2S)");
    return ESP_OK;
}

esp_err_t es7210_deinit(void)
{
    if (!s_initialised) {
        return ESP_OK;
    }

    /* Power down */
    reg_write(ES7210_REG_MIC1_POWER, 0xFF);
    reg_write(ES7210_REG_MIC12_POWER, 0xFF);
    reg_write(ES7210_REG_ANALOG, 0xC0);
    reg_write(ES7210_REG_CLOCK_OFF, 0x7F);
    reg_write(ES7210_REG_POWER_DOWN, 0x07);
    vTaskDelay(pdMS_TO_TICKS(50));

    if (s_es7210_handle != NULL) {
        i2c_master_bus_rm_device(s_es7210_handle);
        s_es7210_handle = NULL;
    }
    s_i2c_bus_handle = NULL;
    s_initialised = false;

    ESP_LOGI(TAG, "ES7210 deinitialised");
    return ESP_OK;
}
