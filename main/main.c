#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "audio_player.h"
#include "watcher_board.h"
#include "watcher_ui.h"
#include "wifi_upload.h"

static const char *TAG = "watcher_dap";

#define MAX_SCAN_DEPTH        (4)
#define PATH_BUF_SIZE         (AUDIO_PLAYER_MAX_PATH_LEN)
#define INITIAL_PLAYLIST_CAP  (32)
#define DEFAULT_VOLUME_PCT    (50)

static const char *s_active_mount = WATCHER_FLASH_MOUNT_POINT;
static const char *s_active_music_dir = WATCHER_FLASH_MOUNT_POINT "/music";

typedef struct {
    char **items;
    size_t count;
    size_t capacity;
} playlist_vec_t;

static bool has_audio_extension(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (dot == NULL || dot == name) {
        return false;
    }

    char ext[8] = {0};
    size_t len = strlen(dot);
    if (len >= sizeof(ext)) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        ext[i] = (char)tolower((unsigned char)dot[i]);
    }

    return (strcmp(ext, ".wav") == 0) || (strcmp(ext, ".mp3") == 0);
}

static bool playlist_push(playlist_vec_t *pl, const char *path)
{
    if (pl->count == pl->capacity) {
        size_t new_cap = (pl->capacity == 0) ? INITIAL_PLAYLIST_CAP : (pl->capacity * 2U);
        char **next = heap_caps_realloc(pl->items, new_cap * sizeof(char *),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (next == NULL) {
            next = realloc(pl->items, new_cap * sizeof(char *));
        }
        if (next == NULL) {
            return false;
        }
        pl->items = next;
        pl->capacity = new_cap;
    }

    size_t len = strlen(path) + 1U;
    char *copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy == NULL) {
        copy = malloc(len);
    }
    if (copy == NULL) {
        return false;
    }
    memcpy(copy, path, len);
    pl->items[pl->count++] = copy;
    return true;
}

static void playlist_free(playlist_vec_t *pl)
{
    for (size_t i = 0; i < pl->count; i++) {
        free(pl->items[i]);
    }
    free(pl->items);
    pl->items = NULL;
    pl->count = 0;
    pl->capacity = 0;
}

static int cmp_str_ptr(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static void scan_music_dir(const char *dir_path, int depth, playlist_vec_t *pl)
{
    if (depth > MAX_SCAN_DEPTH) {
        return;
    }

    DIR *dir = opendir(dir_path);
    if (dir == NULL) {
        ESP_LOGW(TAG, "Cannot open directory %s (errno=%d: %s)",
                 dir_path, errno, strerror(errno));
        return;
    }

    char *full_path = malloc(PATH_BUF_SIZE);
    if (full_path == NULL) {
        ESP_LOGE(TAG, "Out of memory allocating path buffer");
        closedir(dir);
        return;
    }

    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        const char *name = entry->d_name;
        if (name[0] == '.') {
            continue;
        }

        int written = snprintf(full_path, PATH_BUF_SIZE, "%s/%s", dir_path, name);
        if (written < 0 || written >= PATH_BUF_SIZE) {
            continue;
        }

        struct stat st;
        if (stat(full_path, &st) != 0) {
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            scan_music_dir(full_path, depth + 1, pl);
        } else if (S_ISREG(st.st_mode) && has_audio_extension(name)) {
            if (st.st_size == 0) {
                ESP_LOGW(TAG, "Removing empty (0-byte) audio file: %s", full_path);
                unlink(full_path);
            } else {
                playlist_push(pl, full_path);
            }
        }
    }

    free(full_path);
    closedir(dir);
}

static size_t rescan_and_load_playlist(bool auto_play_if_idle)
{
    playlist_vec_t playlist = {0};
    scan_music_dir(s_active_music_dir, 0, &playlist);
    if (playlist.count > 1) {
        qsort(playlist.items, playlist.count, sizeof(char *), cmp_str_ptr);
    }

    printf("\n=== Playlist (%s) ===\n", s_active_music_dir);
    for (size_t i = 0; i < playlist.count; i++) {
        struct stat st;
        unsigned long sz = (stat(playlist.items[i], &st) == 0) ? (unsigned long)st.st_size : 0UL;
        printf("  [%03lu] %s (%lu bytes)\n", (unsigned long)(i + 1), playlist.items[i], sz);
    }
    printf("=== Total tracks: %lu ===\n\n", (unsigned long)playlist.count);

    audio_player_set_playlist((const char *const *)playlist.items, playlist.count);
    watcher_ui_refresh_playlist();

    size_t count = playlist.count;
    if (auto_play_if_idle && count > 0) {
        audio_player_progress_t prog;
        if (audio_player_get_progress(&prog) == ESP_OK &&
            prog.state == AUDIO_PLAYER_STATE_STOPPED) {
            audio_player_play(playlist.items[0]);
        }
    }

    playlist_free(&playlist);
    return count;
}

static void on_wifi_storage_changed(void)
{
    rescan_and_load_playlist(true);
}

static void on_ui_wifi_toggle(void)
{
    if (wifi_upload_is_running()) {
        wifi_upload_stop();
    } else {
        wifi_upload_start(s_active_music_dir, s_active_mount, on_wifi_storage_changed);
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "=== Watcher DAP Boot ===");

    /* 1. Init I2C0, PCA9535 @ 0x21, latch EXP_POWER_ON/OFF (P12) HIGH,
     *    and explicitly drive EXP_Himax_EN (P13) LOW. */
    esp_err_t ret = watcher_board_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Board initialization failed (%s)", esp_err_to_name(ret));
        return;
    }

    /* 2. Init ES8311 DAC (I2C0 0x18), I2S0 TX-only, 5-band EQ DSP, PSRAM ring buffer,
     *    and Core 1 audio_player. */
    ret = audio_player_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Audio player init failed (%s)", esp_err_to_name(ret));
        return;
    }
    audio_player_set_volume(DEFAULT_VOLUME_PCT);

    /* 3. Init 4-screen circular LVGL UI (Core 0), SPD2010 display+touch, encoder K1,
     *    battery ADC, and WS2813-Mini RGB LED. */
    ret = watcher_ui_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "UI init failed (%s)", esp_err_to_name(ret));
    }
    watcher_ui_set_wifi_toggle_cb(on_ui_wifi_toggle);

    /* 4. Mount MicroSD if inserted; otherwise fall back to 16 MB internal FAT flash (/flash)
     *    and auto-start Wi-Fi Upload AP for easy testing without an SD card. */
    bool using_flash_fallback = false;
    ret = watcher_sdcard_mount();
    if (ret == ESP_OK) {
        s_active_mount = WATCHER_SD_MOUNT_POINT;
        s_active_music_dir = WATCHER_SD_MOUNT_POINT "/music";
        ESP_LOGI(TAG, "Active storage: MicroSD (%s)", s_active_music_dir);
    } else {
        ESP_LOGW(TAG, "MicroSD unavailable (%s); falling back to internal 16 MB flash (/flash)",
                 esp_err_to_name(ret));
        if (watcher_flash_mount() != ESP_OK) {
            ESP_LOGE(TAG, "Internal flash mount failed");
            return;
        }
        s_active_mount = WATCHER_FLASH_MOUNT_POINT;
        s_active_music_dir = WATCHER_FLASH_MOUNT_POINT "/music";
        using_flash_fallback = true;
    }

    /* 5. Scan active music directory and auto-play first track if present. */
    size_t tracks = rescan_and_load_playlist(true);

    /* 6. Auto-start Wi-Fi Upload AP when running on internal flash (or when 0 tracks found) */
    if (using_flash_fallback || tracks == 0) {
        wifi_upload_start(s_active_music_dir, s_active_mount, on_wifi_storage_changed);
    }

    /* Periodic playback telemetry over UART0 */
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(3000));
        audio_player_progress_t prog;
        if (audio_player_get_progress(&prog) == ESP_OK &&
            prog.state == AUDIO_PLAYER_STATE_PLAYING) {
            ESP_LOGI(TAG, "Playing [%ld/%lu] %s | %lu.%01lus / %lu.%01lus | %lu Hz %u ch | vol %u%%",
                     (long)(prog.track_index + 1),
                     (unsigned long)prog.playlist_count,
                     prog.track_path,
                     (unsigned long)(prog.elapsed_ms / 1000),
                     (unsigned long)((prog.elapsed_ms % 1000) / 100),
                     (unsigned long)(prog.duration_ms / 1000),
                     (unsigned long)((prog.duration_ms % 1000) / 100),
                     (unsigned long)prog.sample_rate,
                     prog.channels,
                     prog.volume);
        }
    }
}
