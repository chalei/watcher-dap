#include "audio_dsp.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* 5-band center frequencies (Hz) */
static const float s_band_freqs[AUDIO_DSP_NUM_BANDS] = {
    60.0f, 230.0f, 910.0f, 4000.0f, 14000.0f
};
static const float s_band_q = 1.0f;

/* Bass Boost low-shelf parameters */
#define BASS_BOOST_FREQ_HZ  (100.0f)
#define BASS_BOOST_GAIN_DB  (6.0f)
#define BASS_BOOST_SLOPE_Q  (0.707f)

/* Presets: Flat, Acoustic, Rock, Jazz, Pop */
static const int8_t s_preset_gains[AUDIO_EQ_PRESET_COUNT][AUDIO_DSP_NUM_BANDS] = {
    /* FLAT     */ {  0,  0,  0,  0,  0 },
    /* ACOUSTIC */ {  3,  2,  1,  3,  2 },
    /* ROCK     */ {  5,  2, -2,  3,  5 },
    /* JAZZ     */ {  3,  1, -1,  2,  4 },
    /* POP      */ { -1,  3,  4,  2, -1 },
};

static const char *s_preset_names[AUDIO_EQ_PRESET_COUNT + 1] = {
    "FLAT", "ACOUSTIC", "ROCK", "JAZZ", "POP", "CUSTOM"
};

/* Direct Form II Transposed biquad */
typedef struct {
    float b0, b1, b2, a1, a2;
    float z1[2];
    float z2[2];
    bool bypass;
} biquad_t;

#define TOTAL_FILTERS (AUDIO_DSP_NUM_BANDS + 1) /* 5 peaking + 1 low-shelf bass boost */

static biquad_t s_filters[TOTAL_FILTERS];
static audio_dsp_config_t s_cfg = {
    .band_db = {0, 0, 0, 0, 0},
    .bass_boost = false,
    .preset = AUDIO_EQ_PRESET_FLAT,
};
static uint32_t s_sample_rate = 44100;
static bool s_dirty = true;
static bool s_all_bypass = true;
static SemaphoreHandle_t s_dsp_lock = NULL;

static void biquad_set_peaking(biquad_t *bq, float fs, float f0, float q, float gain_db)
{
    if (fabsf(gain_db) < 0.05f || f0 >= fs * 0.45f || fs <= 0.0f) {
        bq->bypass = true;
        return;
    }
    float A = powf(10.0f, gain_db / 40.0f);
    float w0 = 2.0f * (float)M_PI * f0 / fs;
    float cw = cosf(w0);
    float sw = sinf(w0);
    float alpha = sw / (2.0f * q);

    float b0 = 1.0f + alpha * A;
    float b1 = -2.0f * cw;
    float b2 = 1.0f - alpha * A;
    float a0 = 1.0f + alpha / A;
    float a1 = -2.0f * cw;
    float a2 = 1.0f - alpha / A;

    float inv_a0 = 1.0f / a0;
    bq->b0 = b0 * inv_a0;
    bq->b1 = b1 * inv_a0;
    bq->b2 = b2 * inv_a0;
    bq->a1 = a1 * inv_a0;
    bq->a2 = a2 * inv_a0;
    bq->bypass = false;
}

static void biquad_set_lowshelf(biquad_t *bq, float fs, float f0, float q, float gain_db)
{
    if (fabsf(gain_db) < 0.05f || f0 >= fs * 0.45f || fs <= 0.0f) {
        bq->bypass = true;
        return;
    }
    float A = powf(10.0f, gain_db / 40.0f);
    float w0 = 2.0f * (float)M_PI * f0 / fs;
    float cw = cosf(w0);
    float sw = sinf(w0);
    float alpha = sw / (2.0f * q);
    float two_sqrtA_alpha = 2.0f * sqrtf(A) * alpha;

    float b0 = A * ((A + 1.0f) - (A - 1.0f) * cw + two_sqrtA_alpha);
    float b1 = 2.0f * A * ((A - 1.0f) - (A + 1.0f) * cw);
    float b2 = A * ((A + 1.0f) - (A - 1.0f) * cw - two_sqrtA_alpha);
    float a0 = (A + 1.0f) + (A - 1.0f) * cw + two_sqrtA_alpha;
    float a1 = -2.0f * ((A - 1.0f) + (A + 1.0f) * cw);
    float a2 = (A + 1.0f) + (A - 1.0f) * cw - two_sqrtA_alpha;

    float inv_a0 = 1.0f / a0;
    bq->b0 = b0 * inv_a0;
    bq->b1 = b1 * inv_a0;
    bq->b2 = b2 * inv_a0;
    bq->a1 = a1 * inv_a0;
    bq->a2 = a2 * inv_a0;
    bq->bypass = false;
}

static void recompute_filters_locked(bool reset_state)
{
    bool any_active = false;
    for (int i = 0; i < AUDIO_DSP_NUM_BANDS; i++) {
        biquad_set_peaking(&s_filters[i], (float)s_sample_rate, s_band_freqs[i], s_band_q, (float)s_cfg.band_db[i]);
        if (!s_filters[i].bypass) {
            any_active = true;
        }
        if (reset_state) {
            s_filters[i].z1[0] = s_filters[i].z1[1] = 0.0f;
            s_filters[i].z2[0] = s_filters[i].z2[1] = 0.0f;
        }
    }

    biquad_set_lowshelf(&s_filters[AUDIO_DSP_NUM_BANDS],
                        (float)s_sample_rate,
                        BASS_BOOST_FREQ_HZ,
                        BASS_BOOST_SLOPE_Q,
                        s_cfg.bass_boost ? BASS_BOOST_GAIN_DB : 0.0f);
    if (!s_filters[AUDIO_DSP_NUM_BANDS].bypass) {
        any_active = true;
    }
    if (reset_state) {
        s_filters[AUDIO_DSP_NUM_BANDS].z1[0] = s_filters[AUDIO_DSP_NUM_BANDS].z1[1] = 0.0f;
        s_filters[AUDIO_DSP_NUM_BANDS].z2[0] = s_filters[AUDIO_DSP_NUM_BANDS].z2[1] = 0.0f;
    }

    s_all_bypass = !any_active;
    s_dirty = false;
}

void audio_dsp_init(void)
{
    if (s_dsp_lock == NULL) {
        s_dsp_lock = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(s_dsp_lock, portMAX_DELAY);
    memset(s_filters, 0, sizeof(s_filters));
    s_cfg.preset = AUDIO_EQ_PRESET_FLAT;
    s_cfg.bass_boost = false;
    memset(s_cfg.band_db, 0, sizeof(s_cfg.band_db));
    recompute_filters_locked(true);
    xSemaphoreGive(s_dsp_lock);
}

void audio_dsp_set_sample_rate(uint32_t sample_rate)
{
    if (sample_rate == 0 || s_dsp_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_dsp_lock, portMAX_DELAY);
    if (s_sample_rate != sample_rate) {
        s_sample_rate = sample_rate;
        recompute_filters_locked(true);
    }
    xSemaphoreGive(s_dsp_lock);
}

void audio_dsp_apply_preset(audio_eq_preset_t preset)
{
    if (preset >= AUDIO_EQ_PRESET_COUNT || s_dsp_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_dsp_lock, portMAX_DELAY);
    s_cfg.preset = preset;
    memcpy(s_cfg.band_db, s_preset_gains[preset], sizeof(s_cfg.band_db));
    s_dirty = true;
    xSemaphoreGive(s_dsp_lock);
}

void audio_dsp_set_band_gain(uint8_t band_idx, int8_t gain_db)
{
    if (band_idx >= AUDIO_DSP_NUM_BANDS || s_dsp_lock == NULL) {
        return;
    }
    if (gain_db < AUDIO_DSP_MIN_DB) {
        gain_db = AUDIO_DSP_MIN_DB;
    } else if (gain_db > AUDIO_DSP_MAX_DB) {
        gain_db = AUDIO_DSP_MAX_DB;
    }
    xSemaphoreTake(s_dsp_lock, portMAX_DELAY);
    s_cfg.band_db[band_idx] = gain_db;
    s_cfg.preset = AUDIO_EQ_PRESET_CUSTOM;
    s_dirty = true;
    xSemaphoreGive(s_dsp_lock);
}

void audio_dsp_set_bass_boost(bool enable)
{
    if (s_dsp_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_dsp_lock, portMAX_DELAY);
    s_cfg.bass_boost = enable;
    s_dirty = true;
    xSemaphoreGive(s_dsp_lock);
}

void audio_dsp_get_config(audio_dsp_config_t *out_cfg)
{
    if (out_cfg == NULL || s_dsp_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_dsp_lock, portMAX_DELAY);
    *out_cfg = s_cfg;
    xSemaphoreGive(s_dsp_lock);
}

const char *audio_dsp_preset_name(audio_eq_preset_t preset)
{
    if (preset > AUDIO_EQ_PRESET_CUSTOM) {
        return "CUSTOM";
    }
    return s_preset_names[preset];
}

void audio_dsp_process_pcm16(int16_t *pcm, size_t num_frames, uint8_t channels)
{
    if (pcm == NULL || num_frames == 0 || (channels != 1 && channels != 2) || s_dsp_lock == NULL) {
        return;
    }

    if (xSemaphoreTake(s_dsp_lock, 0) == pdTRUE) {
        if (s_dirty) {
            recompute_filters_locked(false);
        }
        if (s_all_bypass) {
            xSemaphoreGive(s_dsp_lock);
            return;
        }

        for (size_t f = 0; f < num_frames; f++) {
            for (uint8_t ch = 0; ch < channels; ch++) {
                float x = (float)pcm[f * channels + ch];
                for (int b = 0; b < TOTAL_FILTERS; b++) {
                    biquad_t *bq = &s_filters[b];
                    if (bq->bypass) {
                        continue;
                    }
                    float y = bq->b0 * x + bq->z1[ch];
                    bq->z1[ch] = bq->b1 * x - bq->a1 * y + bq->z2[ch];
                    bq->z2[ch] = bq->b2 * x - bq->a2 * y;
                    x = y;
                }
                if (x > 32767.0f) {
                    x = 32767.0f;
                } else if (x < -32768.0f) {
                    x = -32768.0f;
                }
                pcm[f * channels + ch] = (int16_t)x;
            }
        }
        xSemaphoreGive(s_dsp_lock);
    }
}
