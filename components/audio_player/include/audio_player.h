#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "audio_dsp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_PLAYER_MAX_PATH_LEN   (256)
#define AUDIO_PLAYER_MAX_META_LEN   (64)

typedef enum {
    AUDIO_PLAYER_STATE_STOPPED = 0,
    AUDIO_PLAYER_STATE_PLAYING,
    AUDIO_PLAYER_STATE_PAUSED,
} audio_player_state_t;

typedef enum {
    AUDIO_REPEAT_OFF = 0,
    AUDIO_REPEAT_ALL,
    AUDIO_REPEAT_ONE,
} audio_repeat_mode_t;

typedef struct {
    audio_player_state_t state;
    char track_path[AUDIO_PLAYER_MAX_PATH_LEN];
    char title[AUDIO_PLAYER_MAX_META_LEN];
    char artist[AUDIO_PLAYER_MAX_META_LEN];
    char codec_info[AUDIO_PLAYER_MAX_META_LEN];
    int32_t track_index;
    uint32_t playlist_count;
    uint32_t elapsed_ms;
    uint32_t duration_ms;
    uint32_t sample_rate;
    uint32_t bitrate;
    uint8_t channels;
    uint8_t volume;          /* 0..100 */
    bool muted;
    bool shuffle;
    audio_repeat_mode_t repeat_mode;
} audio_player_progress_t;

esp_err_t audio_player_init(void);
esp_err_t audio_player_set_playlist(const char *const *paths, size_t count);
size_t    audio_player_get_playlist_count(void);
esp_err_t audio_player_get_playlist_item(size_t index, char *out_path, size_t max_len);
esp_err_t audio_player_sort_playlist(bool descending);

esp_err_t audio_player_play(const char *path);
esp_err_t audio_player_play_index(size_t index);
esp_err_t audio_player_pause_resume(void);
esp_err_t audio_player_stop(void);
esp_err_t audio_player_next(void);
esp_err_t audio_player_prev(void);
esp_err_t audio_player_seek_percent(uint8_t percent);

esp_err_t audio_player_set_volume(uint8_t volume);
esp_err_t audio_player_set_mute(bool mute);
esp_err_t audio_player_toggle_mute(void);
esp_err_t audio_player_set_shuffle(bool enable);
esp_err_t audio_player_cycle_repeat(void);

esp_err_t audio_player_get_progress(audio_player_progress_t *out_progress);

#ifdef __cplusplus
}
#endif
