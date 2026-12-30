#include "watcher_codec.h"

#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "watcher_board.h"

static const char *TAG = "watcher_codec";

/* Match SenseCAP Watcher BSP: cap ES8311 output at 95 to avoid speaker distortion */
#define WATCHER_CODEC_MAX_HW_VOL (95)

static i2s_chan_handle_t s_i2s_tx = NULL;
static const audio_codec_data_if_t *s_data_if = NULL;
static const audio_codec_ctrl_if_t *s_ctrl_if = NULL;
static const audio_codec_if_t *s_es8311_if = NULL;
static esp_codec_dev_handle_t s_play_dev = NULL;
static SemaphoreHandle_t s_codec_lock = NULL;

static bool s_codec_open = false;
static bool s_pa_enabled = false;
static uint32_t s_cur_rate = 0;
static uint8_t s_cur_bits = 0;
static uint8_t s_cur_channels = 0;
static uint8_t s_volume_pct = 50;

static int map_volume_to_hw(uint8_t volume_pct)
{
    if (volume_pct > 100) {
        volume_pct = 100;
    }
    return (int)(((uint32_t)volume_pct * WATCHER_CODEC_MAX_HW_VOL) / 100U);
}

esp_err_t watcher_codec_init(void)
{
    if (s_play_dev != NULL) {
        return ESP_OK;
    }

    i2c_master_bus_handle_t i2c0 = watcher_board_get_i2c0();
    ESP_RETURN_ON_FALSE(i2c0 != NULL, ESP_ERR_INVALID_STATE, TAG, "I2C0 not initialized");

    s_codec_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_codec_lock != NULL, ESP_ERR_NO_MEM, TAG, "Failed to create codec mutex");

    /* Ensure PA is LOW before bringing up I2S/ES8311 */
    ESP_RETURN_ON_ERROR(watcher_audio_pa_set(false), TAG, "Failed to pull EXP_PA_EN LOW");
    s_pa_enabled = false;

    /* 1. Initialize I2S0 TX-only (MCLK=10, BCLK=11, WS=12, DOUT=16; no RX/DIN) */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(WATCHER_AUDIO_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 240;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_i2s_tx, NULL), TAG, "i2s_new_channel failed");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = WATCHER_AUDIO_I2S_MCLK,
            .bclk = WATCHER_AUDIO_I2S_BCLK,
            .ws = WATCHER_AUDIO_I2S_WS,
            .dout = WATCHER_AUDIO_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_i2s_tx, &std_cfg), TAG, "i2s_channel_init_std_mode failed");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_i2s_tx), TAG, "i2s_channel_enable failed");

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = WATCHER_AUDIO_I2S_PORT,
        .rx_handle = NULL,
        .tx_handle = s_i2s_tx,
    };
    s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    ESP_RETURN_ON_FALSE(s_data_if != NULL, ESP_FAIL, TAG, "audio_codec_new_i2s_data failed");

    /* 2. Configure ES8311 DAC at I2C0 7-bit address 0x18 (8-bit 0x30) */
    audio_codec_i2c_cfg_t i2c_cfg = {
        .addr = (uint8_t)(WATCHER_ES8311_I2C_ADDR << 1),
        .bus_handle = i2c0,
        .clock_speed_hz = WATCHER_I2C0_CLK_HZ,
    };
    s_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    ESP_RETURN_ON_FALSE(s_ctrl_if != NULL, ESP_FAIL, TAG, "audio_codec_new_i2c_ctrl failed");

    /* Match SenseCAP Watcher BSP ES8311 settings:
     * - Slave mode with external MCLK on GPIO10
     * - ref_enable = false (no internal DAC reference loopback)
     * - PA controlled externally via PCA9535 P14 (pa_pin = -1, gpio_if = NULL)
     * - hw_gain: pa_voltage = 5.0V, codec_dac_voltage = 3.3V
     */
    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = s_ctrl_if,
        .gpio_if = NULL,
        .sys_cfg = {
            .is_master = false,
            .no_mclk = false,
        },
        .dac_cfg = {
            .ref_enable = false,
            .ref_dac_ch = -1,
            .real_adc_data_ch = -1,
            .headphone = AUDIO_HW_HEADPHONE_AUTO,
        },
        .pa_cfg = {
            .pa_pin = -1,
            .pa_active_low = false,
            .hw_gain = {
                .pa_voltage = 5.0f,
                .codec_dac_voltage = 3.3f,
            },
        },
    };
    s_es8311_if = es8311_codec_new(&es8311_cfg);
    ESP_RETURN_ON_FALSE(s_es8311_if != NULL, ESP_FAIL, TAG, "es8311_codec_new failed");

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = s_es8311_if,
        .data_if = s_data_if,
    };
    s_play_dev = esp_codec_dev_new(&dev_cfg);
    ESP_RETURN_ON_FALSE(s_play_dev != NULL, ESP_FAIL, TAG, "esp_codec_dev_new failed");

    ESP_LOGI(TAG, "ES8311 initialized (I2C0 addr=0x%02X, I2S0 MCLK=%d BCLK=%d WS=%d DOUT=%d)",
             WATCHER_ES8311_I2C_ADDR,
             WATCHER_AUDIO_I2S_MCLK,
             WATCHER_AUDIO_I2S_BCLK,
             WATCHER_AUDIO_I2S_WS,
             WATCHER_AUDIO_I2S_DOUT);

    return ESP_OK;
}

esp_err_t watcher_codec_configure(uint32_t sample_rate, uint8_t bits_per_sample, uint8_t channels)
{
    ESP_RETURN_ON_FALSE(s_play_dev != NULL, ESP_ERR_INVALID_STATE, TAG, "Codec not initialized");
    ESP_RETURN_ON_FALSE(sample_rate > 0 && (channels == 1 || channels == 2) && bits_per_sample == 16,
                        ESP_ERR_INVALID_ARG, TAG, "Unsupported format: %lu Hz, %u-bit, %u ch",
                        (unsigned long)sample_rate, bits_per_sample, channels);

    xSemaphoreTake(s_codec_lock, portMAX_DELAY);

    if (s_codec_open &&
        s_cur_rate == sample_rate &&
        s_cur_bits == bits_per_sample &&
        s_cur_channels == channels) {
        xSemaphoreGive(s_codec_lock);
        return ESP_OK;
    }

    bool was_pa_enabled = s_pa_enabled;
    if (was_pa_enabled) {
        watcher_audio_pa_set(false);
        s_pa_enabled = false;
    }

    if (s_codec_open) {
        esp_codec_dev_close(s_play_dev);
        s_codec_open = false;
    }

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = bits_per_sample,
        .channel = channels,
        .sample_rate = sample_rate,
    };

    int ret = esp_codec_dev_open(s_play_dev, &fs);
    if (ret != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "esp_codec_dev_open failed (%d) for %lu Hz %u ch",
                 ret, (unsigned long)sample_rate, channels);
        xSemaphoreGive(s_codec_lock);
        return ESP_FAIL;
    }

    s_codec_open = true;
    s_cur_rate = sample_rate;
    s_cur_bits = bits_per_sample;
    s_cur_channels = channels;

    esp_codec_dev_set_out_vol(s_play_dev, map_volume_to_hw(s_volume_pct));
    esp_codec_dev_set_out_mute(s_play_dev, !was_pa_enabled);

    if (was_pa_enabled) {
        watcher_audio_pa_set(true);
        s_pa_enabled = true;
    }

    ESP_LOGI(TAG, "Codec configured: %lu Hz, %u-bit, %u ch",
             (unsigned long)sample_rate, bits_per_sample, channels);

    xSemaphoreGive(s_codec_lock);
    return ESP_OK;
}

esp_err_t watcher_codec_set_volume(uint8_t volume_percent)
{
    ESP_RETURN_ON_FALSE(s_play_dev != NULL, ESP_ERR_INVALID_STATE, TAG, "Codec not initialized");
    if (volume_percent > 100) {
        volume_percent = 100;
    }

    xSemaphoreTake(s_codec_lock, portMAX_DELAY);
    s_volume_pct = volume_percent;
    int ret = ESP_CODEC_DEV_OK;
    if (s_codec_open) {
        ret = esp_codec_dev_set_out_vol(s_play_dev, map_volume_to_hw(s_volume_pct));
    }
    xSemaphoreGive(s_codec_lock);

    return (ret == ESP_CODEC_DEV_OK) ? ESP_OK : ESP_FAIL;
}

esp_err_t watcher_codec_set_output_enable(bool enable)
{
    ESP_RETURN_ON_FALSE(s_play_dev != NULL, ESP_ERR_INVALID_STATE, TAG, "Codec not initialized");

    xSemaphoreTake(s_codec_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;

    if (enable) {
        if (s_codec_open) {
            esp_codec_dev_set_out_vol(s_play_dev, map_volume_to_hw(s_volume_pct));
            esp_codec_dev_set_out_mute(s_play_dev, false);
        }
        if (!s_pa_enabled) {
            err = watcher_audio_pa_set(true);
            if (err == ESP_OK) {
                s_pa_enabled = true;
                ESP_LOGI(TAG, "EXP_PA_EN (P14) -> HIGH (audio active)");
                vTaskDelay(pdMS_TO_TICKS(15));
            }
        }
    } else {
        if (s_pa_enabled) {
            err = watcher_audio_pa_set(false);
            s_pa_enabled = false;
            ESP_LOGI(TAG, "EXP_PA_EN (P14) -> LOW (audio idle/paused)");
        }
        if (s_codec_open) {
            esp_codec_dev_set_out_mute(s_play_dev, true);
        }
    }

    xSemaphoreGive(s_codec_lock);
    return err;
}

esp_err_t watcher_codec_write(const void *pcm_data, size_t len_bytes)
{
    if (s_play_dev == NULL || !s_codec_open || pcm_data == NULL || len_bytes == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    int ret = esp_codec_dev_write(s_play_dev, (void *)pcm_data, (int)len_bytes);
    return (ret == ESP_CODEC_DEV_OK) ? ESP_OK : ESP_FAIL;
}
