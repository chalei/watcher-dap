#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* PCA9535 16-bit pin bitmasks (Port 0 = bits 0..7, Port 1 = bits 8..15) */
#define PCA9535_PIN_P00 (1U << 0)
#define PCA9535_PIN_P01 (1U << 1)
#define PCA9535_PIN_P02 (1U << 2)
#define PCA9535_PIN_P03 (1U << 3)
#define PCA9535_PIN_P04 (1U << 4)
#define PCA9535_PIN_P05 (1U << 5)
#define PCA9535_PIN_P06 (1U << 6)
#define PCA9535_PIN_P07 (1U << 7)
#define PCA9535_PIN_P10 (1U << 8)
#define PCA9535_PIN_P11 (1U << 9)
#define PCA9535_PIN_P12 (1U << 10)
#define PCA9535_PIN_P13 (1U << 11)
#define PCA9535_PIN_P14 (1U << 12)
#define PCA9535_PIN_P15 (1U << 13)
#define PCA9535_PIN_P16 (1U << 14)
#define PCA9535_PIN_P17 (1U << 15)

typedef struct pca9535_dev *pca9535_handle_t;

/**
 * @brief Initialize PCA9535 on an existing I2C master bus.
 *
 * Writes the output register BEFORE the direction register so that initial
 * output states (e.g. battery power latch HIGH, Himax EN LOW) are driven
 * glitch-free as soon as output drivers are enabled.
 *
 * @param bus_handle    Initialized I2C master bus handle.
 * @param i2c_addr      7-bit I2C address (0x21 on SenseCAP Watcher).
 * @param clk_speed_hz  I2C clock speed in Hz.
 * @param dir_mask      Direction bitmask (1 = input, 0 = output).
 * @param initial_out   Initial output latch bitmask (1 = HIGH, 0 = LOW).
 * @param out_handle    Returned device handle.
 */
esp_err_t pca9535_init(i2c_master_bus_handle_t bus_handle,
                       uint16_t i2c_addr,
                       uint32_t clk_speed_hz,
                       uint16_t dir_mask,
                       uint16_t initial_out,
                       pca9535_handle_t *out_handle);

/**
 * @brief Deinitialize PCA9535 and free resources.
 */
esp_err_t pca9535_deinit(pca9535_handle_t handle);

/**
 * @brief Set or clear one or more output pins.
 */
esp_err_t pca9535_set_level(pca9535_handle_t handle, uint16_t pin_mask, bool high);

/**
 * @brief Read all 16 input port bits from the device.
 */
esp_err_t pca9535_read_inputs(pca9535_handle_t handle, uint16_t *out_levels);

/**
 * @brief Read the cached output latch register.
 */
uint16_t pca9535_get_output_cache(pca9535_handle_t handle);

#ifdef __cplusplus
}
#endif
