#include "pca9535.h"

#include <stdlib.h>
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "pca9535";

#define PCA9535_REG_INPUT_0   (0x00)
#define PCA9535_REG_OUTPUT_0  (0x02)
#define PCA9535_REG_CONFIG_0  (0x06)

#define PCA9535_I2C_TIMEOUT_MS (50)
#define PCA9535_I2C_RETRIES    (3)

struct pca9535_dev {
    i2c_master_dev_handle_t i2c_dev;
    SemaphoreHandle_t lock;
    uint16_t dir_mask;
    uint16_t out_cache;
};

static esp_err_t pca9535_write_reg16(struct pca9535_dev *dev, uint8_t reg, uint16_t value)
{
    uint8_t buf[3] = {
        reg,
        (uint8_t)(value & 0xFFU),
        (uint8_t)((value >> 8) & 0xFFU),
    };

    esp_err_t ret = ESP_FAIL;
    for (int attempt = 0; attempt < PCA9535_I2C_RETRIES; attempt++) {
        ret = i2c_master_transmit(dev->i2c_dev, buf, sizeof(buf), PCA9535_I2C_TIMEOUT_MS);
        if (ret == ESP_OK) {
            return ESP_OK;
        }
        ESP_LOGW(TAG, "Write reg 0x%02X failed (%s), retry %d/%d",
                 reg, esp_err_to_name(ret), attempt + 1, PCA9535_I2C_RETRIES);
    }
    return ret;
}

static esp_err_t pca9535_read_reg16(struct pca9535_dev *dev, uint8_t reg, uint16_t *out_value)
{
    uint8_t raw[2] = {0, 0};

    esp_err_t ret = ESP_FAIL;
    for (int attempt = 0; attempt < PCA9535_I2C_RETRIES; attempt++) {
        ret = i2c_master_transmit_receive(dev->i2c_dev, &reg, 1, raw, sizeof(raw), PCA9535_I2C_TIMEOUT_MS);
        if (ret == ESP_OK) {
            *out_value = (uint16_t)raw[0] | ((uint16_t)raw[1] << 8);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "Read reg 0x%02X failed (%s), retry %d/%d",
                 reg, esp_err_to_name(ret), attempt + 1, PCA9535_I2C_RETRIES);
    }
    return ret;
}

esp_err_t pca9535_init(i2c_master_bus_handle_t bus_handle,
                       uint16_t i2c_addr,
                       uint32_t clk_speed_hz,
                       uint16_t dir_mask,
                       uint16_t initial_out,
                       pca9535_handle_t *out_handle)
{
    ESP_RETURN_ON_FALSE(bus_handle != NULL && out_handle != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid argument");

    struct pca9535_dev *dev = calloc(1, sizeof(*dev));
    ESP_RETURN_ON_FALSE(dev != NULL, ESP_ERR_NO_MEM, TAG, "Out of memory");

    dev->lock = xSemaphoreCreateMutex();
    if (dev->lock == NULL) {
        free(dev);
        return ESP_ERR_NO_MEM;
    }

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = i2c_addr,
        .scl_speed_hz = clk_speed_hz,
    };

    esp_err_t ret = i2c_master_bus_add_device(bus_handle, &dev_cfg, &dev->i2c_dev);
    if (ret != ESP_OK) {
        vSemaphoreDelete(dev->lock);
        free(dev);
        return ret;
    }

    dev->dir_mask = dir_mask;
    dev->out_cache = initial_out;

    /* Preload output latches BEFORE enabling output drivers to avoid glitches
     * (critical for keeping EXP_POWER_ON/OFF HIGH and EXP_Himax_EN LOW). */
    ret = pca9535_write_reg16(dev, PCA9535_REG_OUTPUT_0, initial_out);
    if (ret != ESP_OK) {
        i2c_master_bus_rm_device(dev->i2c_dev);
        vSemaphoreDelete(dev->lock);
        free(dev);
        return ret;
    }

    ret = pca9535_write_reg16(dev, PCA9535_REG_CONFIG_0, dir_mask);
    if (ret != ESP_OK) {
        i2c_master_bus_rm_device(dev->i2c_dev);
        vSemaphoreDelete(dev->lock);
        free(dev);
        return ret;
    }

    *out_handle = dev;
    return ESP_OK;
}

esp_err_t pca9535_deinit(pca9535_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid handle");
    esp_err_t ret = i2c_master_bus_rm_device(handle->i2c_dev);
    if (handle->lock != NULL) {
        vSemaphoreDelete(handle->lock);
    }
    free(handle);
    return ret;
}

esp_err_t pca9535_set_level(pca9535_handle_t handle, uint16_t pin_mask, bool high)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid handle");

    xSemaphoreTake(handle->lock, portMAX_DELAY);
    uint16_t next = high ? (uint16_t)(handle->out_cache | pin_mask)
                         : (uint16_t)(handle->out_cache & (uint16_t)~pin_mask);

    esp_err_t ret = pca9535_write_reg16(handle, PCA9535_REG_OUTPUT_0, next);
    if (ret == ESP_OK) {
        handle->out_cache = next;
    }
    xSemaphoreGive(handle->lock);
    return ret;
}

esp_err_t pca9535_read_inputs(pca9535_handle_t handle, uint16_t *out_levels)
{
    ESP_RETURN_ON_FALSE(handle != NULL && out_levels != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid argument");
    xSemaphoreTake(handle->lock, portMAX_DELAY);
    esp_err_t ret = pca9535_read_reg16(handle, PCA9535_REG_INPUT_0, out_levels);
    xSemaphoreGive(handle->lock);
    return ret;
}

uint16_t pca9535_get_output_cache(pca9535_handle_t handle)
{
    return (handle != NULL) ? handle->out_cache : 0;
}
