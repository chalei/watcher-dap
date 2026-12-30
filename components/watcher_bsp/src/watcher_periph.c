#include "watcher_board.h"

#include "driver/ledc.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_spd2010.h"
#include "esp_lcd_touch_spd2010.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"

static const char *TAG = "watcher_periph";

/* ============================================================================
 * Backlight (LEDC PWM on GPIO8) & SPD2010 QSPI Display (SPI3)
 * ============================================================================ */

#define LCD_BL_LEDC_TIMER     (LEDC_TIMER_1)
#define LCD_BL_LEDC_CHANNEL   (LEDC_CHANNEL_1)
#define LCD_BL_LEDC_DUTY_RES  (LEDC_TIMER_10_BIT)
#define LCD_BL_LEDC_FREQ_HZ   (5000)

static bool s_bl_inited = false;
static bool s_spi3_inited = false;
static i2c_master_bus_handle_t s_i2c1_bus = NULL;
static led_strip_handle_t s_rgb_led = NULL;
static adc_oneshot_unit_handle_t s_adc_handle = NULL;
static adc_cali_handle_t s_adc_cali = NULL;

esp_err_t watcher_display_set_brightness(uint8_t percent)
{
    if (!s_bl_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (percent > 100) {
        percent = 100;
    }
    uint32_t duty = ((1U << LCD_BL_LEDC_DUTY_RES) * (uint32_t)percent) / 100U;
    if (percent == 100) {
        duty = (1U << LCD_BL_LEDC_DUTY_RES) - 1U;
    }
    ESP_RETURN_ON_ERROR(ledc_set_duty(LEDC_LOW_SPEED_MODE, LCD_BL_LEDC_CHANNEL, duty), TAG, "set_duty failed");
    return ledc_update_duty(LEDC_LOW_SPEED_MODE, LCD_BL_LEDC_CHANNEL);
}

static esp_err_t backlight_init(void)
{
    if (s_bl_inited) {
        return ESP_OK;
    }
    const ledc_timer_config_t timer_cfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LCD_BL_LEDC_DUTY_RES,
        .timer_num = LCD_BL_LEDC_TIMER,
        .freq_hz = LCD_BL_LEDC_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer_cfg), TAG, "LEDC timer config failed");

    const ledc_channel_config_t ch_cfg = {
        .gpio_num = WATCHER_LCD_BL_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LCD_BL_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LCD_BL_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&ch_cfg), TAG, "LEDC channel config failed");

    s_bl_inited = true;
    return watcher_display_set_brightness(0);
}

esp_err_t watcher_display_init(esp_lcd_panel_io_handle_t *out_io,
                               esp_lcd_panel_handle_t *out_panel)
{
    ESP_RETURN_ON_FALSE(out_io != NULL && out_panel != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid args");
    pca9535_handle_t io_exp = watcher_board_get_io_expander();
    ESP_RETURN_ON_FALSE(io_exp != NULL, ESP_ERR_INVALID_STATE, TAG, "Board not initialized");

    /* Power on LCD rail (EXP_LCD_EN / P11 HIGH) */
    ESP_LOGI(TAG, "Enabling EXP_LCD_EN (P11 HIGH)");
    ESP_RETURN_ON_ERROR(pca9535_set_level(io_exp, WATCHER_EXP_LCD_EN, true), TAG, "EXP_LCD_EN failed");
    vTaskDelay(pdMS_TO_TICKS(50));

    ESP_RETURN_ON_ERROR(backlight_init(), TAG, "Backlight init failed");

    if (!s_spi3_inited) {
        const spi_bus_config_t qspi_cfg = {
            .sclk_io_num = WATCHER_LCD_SCLK_GPIO,
            .data0_io_num = WATCHER_LCD_IO0_GPIO,
            .data1_io_num = WATCHER_LCD_IO1_GPIO,
            .data2_io_num = WATCHER_LCD_IO2_GPIO,
            .data3_io_num = WATCHER_LCD_IO3_GPIO,
            .max_transfer_sz = WATCHER_LCD_H_RES * 60 * sizeof(uint16_t),
        };
        ESP_RETURN_ON_ERROR(spi_bus_initialize(WATCHER_LCD_SPI_HOST, &qspi_cfg, SPI_DMA_CH_AUTO),
                            TAG, "SPI3 QSPI bus init failed");
        s_spi3_inited = true;
    }

    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = WATCHER_LCD_CS_GPIO,
        .dc_gpio_num = -1,
        .spi_mode = 3,
        .pclk_hz = WATCHER_LCD_PCLK_HZ,
        .trans_queue_depth = 4,
        .lcd_cmd_bits = 32,
        .lcd_param_bits = 8,
        .flags = {
            .quad_mode = true,
        },
    };
    esp_lcd_panel_io_handle_t io_handle = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)WATCHER_LCD_SPI_HOST,
                                                 &io_cfg, &io_handle),
                        TAG, "LCD panel IO init failed");

    spd2010_vendor_config_t vendor_cfg = {
        .flags = {
            .use_qspi_interface = 1,
        },
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = GPIO_NUM_NC,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = &vendor_cfg,
    };
    esp_lcd_panel_handle_t panel_handle = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_spd2010(io_handle, &panel_cfg, &panel_handle),
                        TAG, "SPD2010 panel init failed");

    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(panel_handle), TAG, "Panel reset failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel_handle), TAG, "Panel init failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(panel_handle, false, false), TAG, "Panel mirror failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(panel_handle, true), TAG, "Panel disp on failed");

    *out_io = io_handle;
    *out_panel = panel_handle;
    ESP_LOGI(TAG, "SPD2010 QSPI LCD ready (412x412 RGB565, SPI3)");
    return ESP_OK;
}

/* ============================================================================
 * Touch Controller (SPD2010 on I2C1 @ 0x53)
 * ============================================================================ */

esp_err_t watcher_touch_init(esp_lcd_touch_handle_t *out_touch)
{
    ESP_RETURN_ON_FALSE(out_touch != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid arg");

    if (s_i2c1_bus == NULL) {
        const i2c_master_bus_config_t i2c1_cfg = {
            .i2c_port = WATCHER_I2C1_PORT,
            .sda_io_num = WATCHER_I2C1_SDA_GPIO,
            .scl_io_num = WATCHER_I2C1_SCL_GPIO,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c1_cfg, &s_i2c1_bus), TAG, "I2C1 bus init failed");
    }

    esp_lcd_panel_io_i2c_config_t tp_io_cfg = ESP_LCD_TOUCH_IO_I2C_SPD2010_CONFIG();
    tp_io_cfg.scl_speed_hz = WATCHER_I2C1_CLK_HZ;

    esp_lcd_panel_io_handle_t tp_io = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(s_i2c1_bus, &tp_io_cfg, &tp_io),
                        TAG, "Touch I2C IO init failed");

    /* Exp_TP_INT is routed to PCA9535 P05, so polling is handled by esp_lvgl_port */
    const esp_lcd_touch_config_t tp_cfg = {
        .x_max = WATCHER_LCD_H_RES,
        .y_max = WATCHER_LCD_V_RES,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = GPIO_NUM_NC,
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = 0,
            .mirror_x = 0,
            .mirror_y = 0,
        },
    };
    esp_lcd_touch_handle_t tp = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_touch_new_i2c_spd2010(tp_io, &tp_cfg, &tp),
                        TAG, "SPD2010 touch init failed");

    /* Initial dummy read + settle delay as recommended by SenseCAP Watcher BSP */
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_lcd_touch_read_data(tp);
    vTaskDelay(pdMS_TO_TICKS(100));

    *out_touch = tp;
    ESP_LOGI(TAG, "SPD2010 Touch ready (I2C1 SDA=%d SCL=%d addr=0x53)",
             WATCHER_I2C1_SDA_GPIO, WATCHER_I2C1_SCL_GPIO);
    return ESP_OK;
}

/* ============================================================================
 * Rotary Encoder K1 (GPIO41/42) + Button (PCA9535 P03)
 * ============================================================================ */

#define ENC_BTN_DEBOUNCE_MS      (30)
#define ENC_BTN_DOUBLE_WIN_MS    (320)
#define ENC_BTN_LONG_PRESS_MS    (3000)

typedef struct {
    watcher_enc_cb_t cb;
    void *user_ctx;
    volatile int32_t step_accum;
    uint8_t prev_ab;
} encoder_ctx_t;

static encoder_ctx_t s_enc;

/* Standard Gray-code quadrature transition table */
static const int8_t s_quad_lut[16] = {
     0, -1,  1,  0,
     1,  0,  0, -1,
    -1,  0,  0,  1,
     0,  1, -1,  0,
};

static void IRAM_ATTR encoder_gpio_isr(void *arg)
{
    (void)arg;
    uint8_t ab = ((uint8_t)gpio_get_level(WATCHER_KNOB_A_GPIO) << 1) |
                 ((uint8_t)gpio_get_level(WATCHER_KNOB_B_GPIO));
    uint8_t idx = (uint8_t)((s_enc.prev_ab << 2) | ab) & 0x0FU;
    s_enc.prev_ab = ab;
    s_enc.step_accum += s_quad_lut[idx];
}

static void encoder_poll_task(void *arg)
{
    (void)arg;
    pca9535_handle_t io_exp = watcher_board_get_io_expander();

    bool btn_pressed = false;
    bool long_fired = false;
    bool wait_initial_release = false;
    int64_t press_start_us = 0;
    bool pending_single = false;
    int64_t last_release_us = 0;

    /* If button is still held from turning the device on, wait until released */
    {
        uint16_t init_in = 0xFFFFU;
        if (io_exp != NULL && pca9535_read_inputs(io_exp, &init_in) == ESP_OK &&
            (init_in & WATCHER_EXP_KNOB_BTN) == 0) {
            wait_initial_release = true;
        }
    }

    while (true) {
        /* 1. Process quadrature steps (2 edges per detent on Watcher roller) */
        int32_t steps = s_enc.step_accum;
        if (steps >= 2) {
            s_enc.step_accum -= 2;
            if (s_enc.cb) {
                s_enc.cb(WATCHER_ENC_EVENT_ROTATE_CW, s_enc.user_ctx);
            }
        } else if (steps <= -2) {
            s_enc.step_accum += 2;
            if (s_enc.cb) {
                s_enc.cb(WATCHER_ENC_EVENT_ROTATE_CCW, s_enc.user_ctx);
            }
        }

        /* 2. Poll push button on PCA9535 P03 (active LOW) */
        uint16_t inputs = 0xFFFFU;
        if (io_exp != NULL && pca9535_read_inputs(io_exp, &inputs) == ESP_OK) {
            bool raw_down = ((inputs & WATCHER_EXP_KNOB_BTN) == 0);
            int64_t now_us = esp_timer_get_time();

            if (wait_initial_release) {
                if (!raw_down) {
                    wait_initial_release = false;
                }
                vTaskDelay(pdMS_TO_TICKS(15));
                continue;
            }

            if (raw_down && !btn_pressed) {
                btn_pressed = true;
                long_fired = false;
                press_start_us = now_us;
            } else if (raw_down && btn_pressed) {
                if (!long_fired && (now_us - press_start_us) >= (ENC_BTN_LONG_PRESS_MS * 1000LL)) {
                    long_fired = true;
                    pending_single = false;
                    if (s_enc.cb) {
                        s_enc.cb(WATCHER_ENC_EVENT_BTN_LONG_3S, s_enc.user_ctx);
                    }
                }
            } else if (!raw_down && btn_pressed) {
                btn_pressed = false;
                int64_t held_ms = (now_us - press_start_us) / 1000LL;
                if (!long_fired && held_ms >= ENC_BTN_DEBOUNCE_MS) {
                    if (pending_single && (now_us - last_release_us) <= (ENC_BTN_DOUBLE_WIN_MS * 1000LL)) {
                        pending_single = false;
                        if (s_enc.cb) {
                            s_enc.cb(WATCHER_ENC_EVENT_BTN_DOUBLE, s_enc.user_ctx);
                        }
                    } else {
                        pending_single = true;
                        last_release_us = now_us;
                    }
                }
            }

            if (pending_single && !btn_pressed &&
                (now_us - last_release_us) > (ENC_BTN_DOUBLE_WIN_MS * 1000LL)) {
                pending_single = false;
                if (s_enc.cb) {
                    s_enc.cb(WATCHER_ENC_EVENT_BTN_SHORT, s_enc.user_ctx);
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

esp_err_t watcher_encoder_init(watcher_enc_cb_t cb, void *user_ctx)
{
    s_enc.cb = cb;
    s_enc.user_ctx = user_ctx;
    s_enc.step_accum = 0;

    const gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << WATCHER_KNOB_A_GPIO) | (1ULL << WATCHER_KNOB_B_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io_cfg), TAG, "Encoder GPIO config failed");

    s_enc.prev_ab = ((uint8_t)gpio_get_level(WATCHER_KNOB_A_GPIO) << 1) |
                    ((uint8_t)gpio_get_level(WATCHER_KNOB_B_GPIO));

    esp_err_t isr_ret = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    if (isr_ret != ESP_OK && isr_ret != ESP_ERR_INVALID_STATE) {
        return isr_ret;
    }
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(WATCHER_KNOB_A_GPIO, encoder_gpio_isr, NULL),
                        TAG, "Encoder A ISR failed");
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(WATCHER_KNOB_B_GPIO, encoder_gpio_isr, NULL),
                        TAG, "Encoder B ISR failed");

    BaseType_t ok = xTaskCreatePinnedToCore(encoder_poll_task, "watcher_enc", 3072, NULL, 4, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "Encoder task alloc failed");

    ESP_LOGI(TAG, "Rotary encoder K1 ready (A=GPIO%d, B=GPIO%d, BTN=PCA9535 P03)",
             WATCHER_KNOB_A_GPIO, WATCHER_KNOB_B_GPIO);
    return ESP_OK;
}

/* ============================================================================
 * Battery ADC (GPIO3 = ADC1_CH2, gated by EXP_BAT_ADC_EN P17)
 * ============================================================================ */

esp_err_t watcher_battery_init(void)
{
    if (s_adc_handle != NULL) {
        return ESP_OK;
    }

    const adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = ADC_UNIT_1,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit_cfg, &s_adc_handle), TAG, "ADC1 init failed");

    const adc_oneshot_chan_cfg_t chan_cfg = {
        .bitwidth = ADC_BITWIDTH_DEFAULT,
        .atten = ADC_ATTEN_DB_2_5,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc_handle, ADC_CHANNEL_2, &chan_cfg),
                        TAG, "ADC1 CH2 config failed");

    const adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .chan = ADC_CHANNEL_2,
        .atten = ADC_ATTEN_DB_2_5,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_adc_cali) != ESP_OK) {
        ESP_LOGW(TAG, "ADC curve fitting calibration unavailable; using raw fallback");
        s_adc_cali = NULL;
    }
    return ESP_OK;
}

esp_err_t watcher_battery_read(uint16_t *out_mv, uint8_t *out_percent)
{
    ESP_RETURN_ON_FALSE(s_adc_handle != NULL, ESP_ERR_INVALID_STATE, TAG, "Battery ADC not initialized");
    pca9535_handle_t io_exp = watcher_board_get_io_expander();
    ESP_RETURN_ON_FALSE(io_exp != NULL, ESP_ERR_INVALID_STATE, TAG, "IO expander not initialized");

    /* Enable EXP_BAT_ADC_EN (P17) HIGH only during ADC sampling */
    ESP_RETURN_ON_ERROR(pca9535_set_level(io_exp, WATCHER_EXP_BAT_ADC_EN, true),
                        TAG, "Failed to enable EXP_BAT_ADC_EN");
    vTaskDelay(pdMS_TO_TICKS(10));

    int32_t mv_sum = 0;
    const int samples = 8;
    for (int i = 0; i < samples; i++) {
        int raw = 0;
        int mv = 0;
        if (adc_oneshot_read(s_adc_handle, ADC_CHANNEL_2, &raw) == ESP_OK) {
            if (s_adc_cali != NULL) {
                adc_cali_raw_to_voltage(s_adc_cali, raw, &mv);
            } else {
                mv = (raw * 1100) / 4095;
            }
            mv_sum += (mv * 82) / 20;
        }
    }

    /* Immediately turn off EXP_BAT_ADC_EN (P17 LOW) to prevent divider drain */
    pca9535_set_level(io_exp, WATCHER_EXP_BAT_ADC_EN, false);

    int32_t voltage = mv_sum / samples;
    int32_t pct = (-1 * voltage * voltage + 9016 * voltage - 19189000) / 10000;
    if (pct > 100) {
        pct = 100;
    } else if (pct < 0) {
        pct = 0;
    }

    if (out_mv != NULL) {
        *out_mv = (uint16_t)voltage;
    }
    if (out_percent != NULL) {
        *out_percent = (uint8_t)pct;
    }
    return ESP_OK;
}

/* ============================================================================
 * WS2813-Mini RGB LED (GPIO40)
 * ============================================================================ */

esp_err_t watcher_rgb_init(void)
{
    if (s_rgb_led != NULL) {
        return ESP_OK;
    }

    const led_strip_config_t strip_cfg = {
        .strip_gpio_num = WATCHER_RGB_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags.invert_out = false,
    };
    const led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .flags.with_dma = false,
    };
    ESP_RETURN_ON_ERROR(led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_rgb_led),
                        TAG, "RGB LED init failed");
    return watcher_rgb_set(0, 0, 0);
}

esp_err_t watcher_rgb_set(uint8_t r, uint8_t g, uint8_t b)
{
    if (s_rgb_led == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_RETURN_ON_ERROR(led_strip_set_pixel(s_rgb_led, 0, r, g, b), TAG, "RGB set_pixel failed");
    return led_strip_refresh(s_rgb_led);
}

/* ============================================================================
 * Clean Global Power Off (3s Encoder Long Press)
 * ============================================================================ */

void watcher_board_power_off(void)
{
    ESP_LOGW(TAG, "Powering off cleanly: PA LOW, BL OFF, LED OFF, EXP_POWER_ON/OFF (P12) LOW");

    watcher_audio_pa_set(false);
    watcher_display_set_brightness(0);
    watcher_rgb_set(0, 0, 0);

    pca9535_handle_t io_exp = watcher_board_get_io_expander();
    if (io_exp != NULL) {
        /* Cut peripheral rails and keep Himax LOW */
        pca9535_set_level(io_exp,
                          WATCHER_EXP_CODEC_PA_EN | WATCHER_EXP_LCD_EN |
                          WATCHER_EXP_SD_EN | WATCHER_EXP_BAT_ADC_EN |
                          WATCHER_EXP_HIMAX_EN,
                          false);
        vTaskDelay(pdMS_TO_TICKS(50));
        /* Release battery power latch (P12 LOW) */
        pca9535_set_level(io_exp, WATCHER_EXP_POWER_ON_OFF, false);
    }

    /* If USB VBUS keeps the ESP32-S3 powered after P12 goes LOW, wait for the
     * user to release the button and then hold the same roller button for 3s
     * to power back ON via clean restart. */
    if (io_exp != NULL) {
        uint16_t inputs = 0xFFFFU;
        while (pca9535_read_inputs(io_exp, &inputs) == ESP_OK &&
               (inputs & WATCHER_EXP_KNOB_BTN) == 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }

        ESP_LOGI(TAG, "Powered off (USB standby): hold roller button 3s to turn back on");
        int held_ms = 0;
        while (true) {
            if (pca9535_read_inputs(io_exp, &inputs) == ESP_OK &&
                (inputs & WATCHER_EXP_KNOB_BTN) == 0) {
                held_ms += 50;
                if (held_ms >= ENC_BTN_LONG_PRESS_MS) {
                    ESP_LOGI(TAG, "3s hold detected: turning device back on");
                    esp_restart();
                }
            } else {
                held_ms = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
