#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch.h"
#include "pca9535.h"

#ifdef __cplusplus
extern "C" {
#endif

/* General I2C0 bus (PCA9535, RTC, ES8311) */
#define WATCHER_I2C0_PORT      (I2C_NUM_0)
#define WATCHER_I2C0_SDA_GPIO  (GPIO_NUM_47)
#define WATCHER_I2C0_SCL_GPIO  (GPIO_NUM_48)
#define WATCHER_I2C0_CLK_HZ    (400000)

/* Touch I2C1 bus (SPD2010 touch @ 0x53) */
#define WATCHER_I2C1_PORT      (I2C_NUM_1)
#define WATCHER_I2C1_SDA_GPIO  (GPIO_NUM_39)
#define WATCHER_I2C1_SCL_GPIO  (GPIO_NUM_38)
#define WATCHER_I2C1_CLK_HZ    (400000)

/* PCA9535 IO Expander */
#define WATCHER_PCA9535_ADDR   (0x21)
#define WATCHER_IO_EXP_INT     (GPIO_NUM_2)

/* PCA9535 Port 0 (Inputs) */
#define WATCHER_EXP_CHRG_DET     PCA9535_PIN_P00
#define WATCHER_EXP_STDBY_DET    PCA9535_PIN_P01
#define WATCHER_EXP_VBUS_IN_DET  PCA9535_PIN_P02
#define WATCHER_EXP_KNOB_BTN     PCA9535_PIN_P03  /* Active LOW: 0 = pressed */
#define WATCHER_EXP_SD_DET       PCA9535_PIN_P04  /* Active LOW: 0 = inserted */
#define WATCHER_EXP_TOUCH_INT    PCA9535_PIN_P05  /* Exp_TP_INT */
/* P06 (Himax SPI SYNC) and P07 (Himax RST) are intentionally unused */

/* PCA9535 Port 1 (Power / Enable rails + BAT_DET input) */
#define WATCHER_EXP_SD_EN        PCA9535_PIN_P10  /* BSP_PWR_SDCARD */
#define WATCHER_EXP_LCD_EN       PCA9535_PIN_P11  /* BSP_PWR_LCD */
#define WATCHER_EXP_POWER_ON_OFF PCA9535_PIN_P12  /* BSP_PWR_SYSTEM (battery latch) */
#define WATCHER_EXP_HIMAX_EN     PCA9535_PIN_P13  /* BSP_PWR_AI_CHIP (MUST stay LOW) */
#define WATCHER_EXP_CODEC_PA_EN  PCA9535_PIN_P14  /* BSP_PWR_CODEC_PA (EXP_PA_EN) */
#define WATCHER_EXP_BAT_DET      PCA9535_PIN_P15  /* BSP_PWR_BAT_DET (input) */
#define WATCHER_EXP_GROVE_EN     PCA9535_PIN_P16  /* BSP_PWR_GROVE */
#define WATCHER_EXP_BAT_ADC_EN   PCA9535_PIN_P17  /* BSP_PWR_BAT_ADC */

/* Direction mask: 1 = input (P00..P07 | P15), 0 = output (P10..P14, P16, P17) */
#define WATCHER_EXP_DIR_MASK     (0x20FFU)

/* SPI2 MicroSD Card (GPIO21 Himax CS is intentionally untouched) */
#define WATCHER_SD_SPI_HOST      (SPI2_HOST)
#define WATCHER_SD_SPI_SCLK_GPIO (GPIO_NUM_4)
#define WATCHER_SD_SPI_MOSI_GPIO (GPIO_NUM_5)
#define WATCHER_SD_SPI_MISO_GPIO (GPIO_NUM_6)
#define WATCHER_SD_SPI_CS_GPIO   (GPIO_NUM_46)

/* SPI3 QSPI Display (SPD2010 412x412 RGB565) */
#define WATCHER_LCD_SPI_HOST     (SPI3_HOST)
#define WATCHER_LCD_H_RES        (412)
#define WATCHER_LCD_V_RES        (412)
#define WATCHER_LCD_SCLK_GPIO    (GPIO_NUM_7)
#define WATCHER_LCD_CS_GPIO      (GPIO_NUM_45)
#define WATCHER_LCD_IO0_GPIO     (GPIO_NUM_9)
#define WATCHER_LCD_IO1_GPIO     (GPIO_NUM_1)
#define WATCHER_LCD_IO2_GPIO     (GPIO_NUM_14)
#define WATCHER_LCD_IO3_GPIO     (GPIO_NUM_13)
#define WATCHER_LCD_BL_GPIO      (GPIO_NUM_8)
#define WATCHER_LCD_PCLK_HZ      (40 * 1000 * 1000)

/* Rotary Encoder K1 (push button is WATCHER_EXP_KNOB_BTN on PCA9535 P03) */
#define WATCHER_KNOB_A_GPIO      (GPIO_NUM_41)
#define WATCHER_KNOB_B_GPIO      (GPIO_NUM_42)

/* Battery ADC (GPIO3 = ADC1_CHANNEL_2, gated by EXP_BAT_ADC_EN P17) */
#define WATCHER_BAT_ADC_GPIO     (GPIO_NUM_3)

/* WS2813-Mini RGB LED */
#define WATCHER_RGB_LED_GPIO     (GPIO_NUM_40)

/* Audio I2S0 + ES8311 DAC (ES7243E mic ADC @ 0x14 and DIN GPIO15 intentionally unused) */
#define WATCHER_AUDIO_I2S_PORT   (0)
#define WATCHER_AUDIO_I2S_MCLK   (GPIO_NUM_10)
#define WATCHER_AUDIO_I2S_BCLK   (GPIO_NUM_11)
#define WATCHER_AUDIO_I2S_WS     (GPIO_NUM_12)
#define WATCHER_AUDIO_I2S_DOUT   (GPIO_NUM_16)
#define WATCHER_ES8311_I2C_ADDR  (0x18) /* 7-bit address (0x30 in 8-bit format) */

#define WATCHER_SD_MOUNT_POINT     "/sdcard"
#define WATCHER_SD_MAX_FILES       (10)
#define WATCHER_FLASH_MOUNT_POINT  "/flash"
#define WATCHER_FLASH_PARTITION    "storage"

typedef enum {
    WATCHER_ENC_EVENT_ROTATE_CW = 0,
    WATCHER_ENC_EVENT_ROTATE_CCW,
    WATCHER_ENC_EVENT_BTN_SHORT,
    WATCHER_ENC_EVENT_BTN_DOUBLE,
    WATCHER_ENC_EVENT_BTN_LONG_3S,
} watcher_enc_event_t;

typedef void (*watcher_enc_cb_t)(watcher_enc_event_t event, void *user_ctx);

/* Core Board & Power */
esp_err_t watcher_board_init(void);
esp_err_t watcher_sdcard_power_set(bool enable);
esp_err_t watcher_audio_pa_set(bool enable);
esp_err_t watcher_sdcard_is_inserted(bool *out_inserted);
esp_err_t watcher_sdcard_mount(void);
esp_err_t watcher_sdcard_unmount(void);
bool      watcher_sdcard_is_mounted(void);

/* Internal 16 MB FAT Flash Storage (/flash) for testing without SD card */
esp_err_t watcher_flash_mount(void);
bool      watcher_flash_is_mounted(void);
esp_err_t watcher_storage_get_space(const char *mount_point, uint64_t *out_total_bytes, uint64_t *out_free_bytes);

void watcher_board_power_off(void);

i2c_master_bus_handle_t watcher_board_get_i2c0(void);
pca9535_handle_t watcher_board_get_io_expander(void);

/* Display (SPD2010 QSPI) & Backlight (GPIO8 PWM) */
esp_err_t watcher_display_init(esp_lcd_panel_io_handle_t *out_io,
                               esp_lcd_panel_handle_t *out_panel);
esp_err_t watcher_display_set_brightness(uint8_t percent);

/* Touch (SPD2010 I2C1 @ 0x53) */
esp_err_t watcher_touch_init(esp_lcd_touch_handle_t *out_touch);

/* Rotary Encoder K1 (GPIO41/42 + PCA9535 P03) */
esp_err_t watcher_encoder_init(watcher_enc_cb_t cb, void *user_ctx);

/* Battery ADC (GPIO3, gated by EXP_BAT_ADC_EN P17) */
esp_err_t watcher_battery_init(void);
esp_err_t watcher_battery_read(uint16_t *out_mv, uint8_t *out_percent);

/* WS2813-Mini RGB LED (GPIO40) */
esp_err_t watcher_rgb_init(void);
esp_err_t watcher_rgb_set(uint8_t r, uint8_t g, uint8_t b);

#ifdef __cplusplus
}
#endif
