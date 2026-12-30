#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_DSP_NUM_BANDS (5)
#define AUDIO_DSP_MIN_DB    (-12)
#define AUDIO_DSP_MAX_DB    (12)

typedef enum {
    AUDIO_EQ_PRESET_FLAT = 0,
    AUDIO_EQ_PRESET_ACOUSTIC,
    AUDIO_EQ_PRESET_ROCK,
    AUDIO_EQ_PRESET_JAZZ,
    AUDIO_EQ_PRESET_POP,
    AUDIO_EQ_PRESET_COUNT,
    AUDIO_EQ_PRESET_CUSTOM = AUDIO_EQ_PRESET_COUNT,
} audio_eq_preset_t;

typedef struct {
    int8_t band_db[AUDIO_DSP_NUM_BANDS]; /* 60Hz, 230Hz, 910Hz, 4kHz, 14kHz (-12..+12 dB) */
    bool bass_boost;
    audio_eq_preset_t preset;
} audio_dsp_config_t;

/**
 * @brief Initialize DSP state (defaults to Flat, Bass Boost OFF).
 */
void audio_dsp_init(void);

/**
 * @brief Update active sample rate and recalculate biquad filter coefficients.
 */
void audio_dsp_set_sample_rate(uint32_t sample_rate);

/**
 * @brief Apply a named EQ preset (Flat, Acoustic, Rock, Jazz, Pop).
 */
void audio_dsp_apply_preset(audio_eq_preset_t preset);

/**
 * @brief Set gain for a single EQ band (0..4, -12..+12 dB). Marks preset as Custom.
 */
void audio_dsp_set_band_gain(uint8_t band_idx, int8_t gain_db);

/**
 * @brief Enable or disable the low-shelf Bass Boost filter.
 */
void audio_dsp_set_bass_boost(bool enable);

/**
 * @brief Get a thread-safe snapshot of the current EQ/DSP configuration.
 */
void audio_dsp_get_config(audio_dsp_config_t *out_cfg);

/**
 * @brief Human-readable preset name ("FLAT", "ACOUSTIC", "ROCK", "JAZZ", "POP", "CUSTOM").
 */
const char *audio_dsp_preset_name(audio_eq_preset_t preset);

/**
 * @brief Process interleaved 16-bit signed PCM in-place (Core 1, before I2S0 output).
 */
void audio_dsp_process_pcm16(int16_t *pcm, size_t num_frames, uint8_t channels);

#ifdef __cplusplus
}
#endif
