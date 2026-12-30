#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_UPLOAD_AP_SSID  "Watcher-DAP"
#define WIFI_UPLOAD_AP_PASS  "watcherdap"
#define WIFI_UPLOAD_URL      "http://192.168.4.1"

typedef void (*wifi_upload_change_cb_t)(void);

/**
 * @brief Start Wi-Fi SoftAP ("Watcher-DAP" / "watcherdap") and HTTP upload server at 192.168.4.1.
 *
 * @param music_dir    Target directory for uploaded tracks (e.g. "/flash/music" or "/sdcard/music").
 * @param mount_point  Mount point for storage space reporting (e.g. "/flash" or "/sdcard").
 * @param on_change    Optional callback invoked after a track is uploaded or deleted.
 */
esp_err_t wifi_upload_start(const char *music_dir,
                            const char *mount_point,
                            wifi_upload_change_cb_t on_change);

/**
 * @brief Stop HTTP upload server and Wi-Fi SoftAP to save battery.
 */
esp_err_t wifi_upload_stop(void);

/**
 * @brief Returns true if Wi-Fi Upload SoftAP + HTTP server is currently active.
 */
bool wifi_upload_is_running(void);

#ifdef __cplusplus
}
#endif
