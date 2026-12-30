#include "watcher_board.h"

#include <stdio.h>
#include <sys/stat.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"
#include "wear_levelling.h"

static const char *TAG = "watcher_board";

static i2c_master_bus_handle_t s_i2c0_bus = NULL;
static pca9535_handle_t s_io_exp = NULL;
static bool s_spi2_inited = false;
static sdmmc_card_t *s_sd_card = NULL;
static wl_handle_t s_flash_wl = WL_INVALID_HANDLE;
static bool s_flash_mounted = false;

esp_err_t watcher_board_init(void)
{
    if (s_io_exp != NULL) {
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Initializing I2C0 (SDA=GPIO%d, SCL=GPIO%d, %d Hz)",
             WATCHER_I2C0_SDA_GPIO, WATCHER_I2C0_SCL_GPIO, WATCHER_I2C0_CLK_HZ);

    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = WATCHER_I2C0_PORT,
        .sda_io_num = WATCHER_I2C0_SDA_GPIO,
        .scl_io_num = WATCHER_I2C0_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = false,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_i2c0_bus), TAG, "I2C0 bus init failed");

    /* Initial PCA9535 output state:
     * - EXP_Himax_EN (P13) = LOW (strict Himax ban)
     * - All peripheral rails LOW until enabled.
     * - On battery cold boot (VBUS absent, power-on reset), verify the roller button (P03)
     *   stays held (~1s boot + 2s hold = ~3s total) before latching P12 HIGH.
     */
    const uint16_t initial_out = 0x0000U;

    ESP_LOGI(TAG, "Initializing PCA9535 at 0x%02X (dir=0x%04X)",
             WATCHER_PCA9535_ADDR, WATCHER_EXP_DIR_MASK);

    esp_err_t ret = pca9535_init(s_i2c0_bus,
                                 WATCHER_PCA9535_ADDR,
                                 WATCHER_I2C0_CLK_HZ,
                                 WATCHER_EXP_DIR_MASK,
                                 initial_out,
                                 &s_io_exp);
    ESP_RETURN_ON_ERROR(ret, TAG, "PCA9535 init failed");

    /* Explicitly enforce Himax disabled (P13 LOW) */
    ESP_RETURN_ON_ERROR(pca9535_set_level(s_io_exp, WATCHER_EXP_HIMAX_EN, false),
                        TAG, "Failed to drive EXP_Himax_EN LOW");

    uint16_t inputs = 0;
    ESP_RETURN_ON_ERROR(pca9535_read_inputs(s_io_exp, &inputs), TAG, "Failed to read PCA9535 inputs");

    bool vbus_present = ((inputs & WATCHER_EXP_VBUS_IN_DET) == 0);
    if (esp_reset_reason() == ESP_RST_POWERON && !vbus_present) {
        ESP_LOGI(TAG, "Battery cold boot: hold roller button (~3s total) to turn on");
        int held_ms = 0;
        const int target_ms = 2000; /* ~1s ROM/IDF boot + 2s = ~3s total hold */
        while (held_ms < target_ms) {
            if (pca9535_read_inputs(s_io_exp, &inputs) == ESP_OK &&
                (inputs & WATCHER_EXP_KNOB_BTN) == 0) {
                vTaskDelay(pdMS_TO_TICKS(50));
                held_ms += 50;
            } else {
                ESP_LOGW(TAG, "Button released early (%d ms); staying off", held_ms);
                pca9535_set_level(s_io_exp, WATCHER_EXP_POWER_ON_OFF, false);
                while (true) {
                    vTaskDelay(pdMS_TO_TICKS(1000));
                }
            }
        }
    }

    /* Latch EXP_POWER_ON/OFF (P12) HIGH */
    ESP_RETURN_ON_ERROR(pca9535_set_level(s_io_exp, WATCHER_EXP_POWER_ON_OFF, true),
                        TAG, "Failed to latch EXP_POWER_ON/OFF HIGH");

    ESP_RETURN_ON_ERROR(pca9535_read_inputs(s_io_exp, &inputs), TAG, "Failed to read PCA9535 inputs");
    ESP_LOGI(TAG, "PCA9535 ready: POWER_ON/OFF(P12)=HIGH, Himax_EN(P13)=LOW, VBUS=%d, inputs=0x%04X",
             vbus_present ? 1 : 0, inputs);

    return ESP_OK;
}

esp_err_t watcher_sdcard_power_set(bool enable)
{
    ESP_RETURN_ON_FALSE(s_io_exp != NULL, ESP_ERR_INVALID_STATE, TAG, "Board not initialized");
    return pca9535_set_level(s_io_exp, WATCHER_EXP_SD_EN, enable);
}

esp_err_t watcher_audio_pa_set(bool enable)
{
    ESP_RETURN_ON_FALSE(s_io_exp != NULL, ESP_ERR_INVALID_STATE, TAG, "Board not initialized");
    return pca9535_set_level(s_io_exp, WATCHER_EXP_CODEC_PA_EN, enable);
}

esp_err_t watcher_sdcard_is_inserted(bool *out_inserted)
{
    ESP_RETURN_ON_FALSE(s_io_exp != NULL, ESP_ERR_INVALID_STATE, TAG, "Board not initialized");
    ESP_RETURN_ON_FALSE(out_inserted != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid argument");

    uint16_t inputs = 0;
    ESP_RETURN_ON_ERROR(pca9535_read_inputs(s_io_exp, &inputs), TAG, "Failed to read SD_DET");

    /* SD_DET (P04) is active LOW */
    *out_inserted = ((inputs & WATCHER_EXP_SD_DET) == 0);
    return ESP_OK;
}

static esp_err_t watcher_spi2_init(void)
{
    if (s_spi2_inited) {
        return ESP_OK;
    }

    const spi_bus_config_t spi_cfg = {
        .mosi_io_num = WATCHER_SD_SPI_MOSI_GPIO,
        .miso_io_num = WATCHER_SD_SPI_MISO_GPIO,
        .sclk_io_num = WATCHER_SD_SPI_SCLK_GPIO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4095,
    };

    ESP_LOGI(TAG, "Initializing SPI2 (SCK=GPIO%d, MOSI=GPIO%d, MISO=GPIO%d)",
             WATCHER_SD_SPI_SCLK_GPIO, WATCHER_SD_SPI_MOSI_GPIO, WATCHER_SD_SPI_MISO_GPIO);
    ESP_RETURN_ON_ERROR(spi_bus_initialize(WATCHER_SD_SPI_HOST, &spi_cfg, SPI_DMA_CH_AUTO),
                        TAG, "SPI2 bus init failed");

    s_spi2_inited = true;
    return ESP_OK;
}

esp_err_t watcher_sdcard_mount(void)
{
    if (s_sd_card != NULL) {
        return ESP_OK;
    }
    ESP_RETURN_ON_FALSE(s_io_exp != NULL, ESP_ERR_INVALID_STATE, TAG, "Board not initialized");

    /* Enable SD card power rail (P10 HIGH) and wait for power stabilization */
    ESP_LOGI(TAG, "Enabling EXP_SD_EN (P10 HIGH)");
    ESP_RETURN_ON_ERROR(watcher_sdcard_power_set(true), TAG, "Failed to enable EXP_SD_EN");
    vTaskDelay(pdMS_TO_TICKS(50));

    /* Check card detect switch (P04, active LOW) */
    bool inserted = false;
    ESP_RETURN_ON_ERROR(watcher_sdcard_is_inserted(&inserted), TAG, "Failed to check SD_DET");
    ESP_LOGI(TAG, "SD_DET (P04): %s", inserted ? "card detected" : "no card inserted");
    if (!inserted) {
        return ESP_ERR_NOT_FOUND;
    }

    ESP_RETURN_ON_ERROR(watcher_spi2_init(), TAG, "Failed to init SPI2");

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = WATCHER_SD_SPI_HOST;

    sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_cfg.gpio_cs = WATCHER_SD_SPI_CS_GPIO;
    slot_cfg.host_id = host.slot;

    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = WATCHER_SD_MAX_FILES,
        .allocation_unit_size = 16 * 1024,
    };

    ESP_LOGI(TAG, "Mounting FAT32 MicroSD at %s (CS=GPIO%d)",
             WATCHER_SD_MOUNT_POINT, WATCHER_SD_SPI_CS_GPIO);
    esp_err_t ret = esp_vfs_fat_sdspi_mount(WATCHER_SD_MOUNT_POINT,
                                            &host,
                                            &slot_cfg,
                                            &mount_cfg,
                                            &s_sd_card);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount MicroSD (%s)", esp_err_to_name(ret));
        return ret;
    }

    sdmmc_card_print_info(stdout, s_sd_card);
    return ESP_OK;
}

esp_err_t watcher_sdcard_unmount(void)
{
    if (s_sd_card != NULL) {
        ESP_RETURN_ON_ERROR(esp_vfs_fat_sdcard_unmount(WATCHER_SD_MOUNT_POINT, s_sd_card),
                            TAG, "Failed to unmount MicroSD");
        s_sd_card = NULL;
    }
    if (s_io_exp != NULL) {
        ESP_RETURN_ON_ERROR(watcher_sdcard_power_set(false), TAG, "Failed to disable EXP_SD_EN");
    }
    return ESP_OK;
}

bool watcher_sdcard_is_mounted(void)
{
    return (s_sd_card != NULL);
}

esp_err_t watcher_flash_mount(void)
{
    if (s_flash_mounted) {
        return ESP_OK;
    }

    const esp_vfs_fat_mount_config_t mount_cfg = {
        .format_if_mount_failed = true,
        .max_files = 8,
        .allocation_unit_size = CONFIG_WL_SECTOR_SIZE,
    };

    ESP_LOGI(TAG, "Mounting internal FAT flash partition '%s' at %s",
             WATCHER_FLASH_PARTITION, WATCHER_FLASH_MOUNT_POINT);

    esp_err_t ret = esp_vfs_fat_spiflash_mount_rw_wl(WATCHER_FLASH_MOUNT_POINT,
                                                     WATCHER_FLASH_PARTITION,
                                                     &mount_cfg,
                                                     &s_flash_wl);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount internal flash FATFS (%s)", esp_err_to_name(ret));
        return ret;
    }

    s_flash_mounted = true;

    /* Ensure /flash/music directory exists */
    mkdir(WATCHER_FLASH_MOUNT_POINT "/music", 0755);

    uint64_t total = 0, free_b = 0;
    if (watcher_storage_get_space(WATCHER_FLASH_MOUNT_POINT, &total, &free_b) == ESP_OK) {
        ESP_LOGI(TAG, "Internal flash ready: %.2f MB free / %.2f MB total",
                 (double)free_b / (1024.0 * 1024.0),
                 (double)total / (1024.0 * 1024.0));
    }
    return ESP_OK;
}

bool watcher_flash_is_mounted(void)
{
    return s_flash_mounted;
}

esp_err_t watcher_storage_get_space(const char *mount_point, uint64_t *out_total_bytes, uint64_t *out_free_bytes)
{
    ESP_RETURN_ON_FALSE(mount_point != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid mount point");
    return esp_vfs_fat_info(mount_point, out_total_bytes, out_free_bytes);
}

i2c_master_bus_handle_t watcher_board_get_i2c0(void)
{
    return s_i2c0_bus;
}

pca9535_handle_t watcher_board_get_io_expander(void)
{
    return s_io_exp;
}
