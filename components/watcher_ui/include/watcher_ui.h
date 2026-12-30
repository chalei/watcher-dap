#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize SPD2010 QSPI display, SPD2010 I2C1 touch, LVGL port (Core 0),
 *        rotary encoder K1, battery monitor, RGB LED status, and the 4 circular screens.
 */
esp_err_t watcher_ui_init(void);

/**
 * @brief Rebuild the Music Library list after the playlist is loaded or updated.
 */
void watcher_ui_refresh_playlist(void);

/**
 * @brief Register a callback invoked when the user taps the Wi-Fi Upload toggle on Screen 3.
 */
void watcher_ui_set_wifi_toggle_cb(void (*cb)(void));

#ifdef __cplusplus
}
#endif
