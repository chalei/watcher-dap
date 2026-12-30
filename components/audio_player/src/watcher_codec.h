#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize I2S0 (TX-only) and ES8311 DAC at I2C0 0x18.
 *
 * Leaves EXP_PA_EN (PCA9535 P14) LOW and DAC muted until playback begins.
 * Does NOT initialize ES7243E microphone ADC or I2S RX.
 */
esp_err_t watcher_codec_init(void);

/**
 * @brief Configure ES8311 and I2S0 for the given PCM format.
 */
esp_err_t watcher_codec_configure(uint32_t sample_rate, uint8_t bits_per_sample, uint8_t channels);

/**
 * @brief Set playback volume (0..100). Mapped safely to prevent speaker clipping.
 */
esp_err_t watcher_codec_set_volume(uint8_t volume_percent);

/**
 * @brief Enable or disable speaker output (DAC mute + PCA9535 P14 EXP_PA_EN).
 */
esp_err_t watcher_codec_set_output_enable(bool enable);

/**
 * @brief Write interleaved 16-bit PCM bytes to ES8311 over I2S0.
 */
esp_err_t watcher_codec_write(const void *pcm_data, size_t len_bytes);

#ifdef __cplusplus
}
#endif
