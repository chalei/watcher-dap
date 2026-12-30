#include "audio_player.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "audio_dsp.h"
#include "decoder/impl/esp_mp3_dec.h"
#include "watcher_codec.h"

static const char *TAG = "audio_player";

/* PSRAM stream ring buffer size (128 KB) */
#define PSRAM_RINGBUF_SIZE       (128 * 1024)
#define SD_READ_CHUNK_SIZE       (4096)
#define WAV_PCM_CHUNK_SIZE       (2048)
#define MP3_IN_BUF_SIZE          (4096)
#define MP3_OUT_BUF_INIT_SIZE    (8192)

#define PLAYER_TASK_STACK_SIZE   (8192)
#define PLAYER_TASK_PRIORITY     (5)
#define PLAYER_TASK_CORE         (1)

#define READER_TASK_STACK_SIZE   (4096)
#define READER_TASK_PRIORITY     (4)
#define READER_TASK_CORE         (0)

/* ============================================================================
 * PSRAM Stream Ring Buffer (Single-Producer / Single-Consumer)
 * ============================================================================ */

typedef struct {
    uint8_t *buf;
    size_t capacity;
    size_t head;
    size_t tail;
    size_t used;
    bool eof;
    bool aborted;
    SemaphoreHandle_t lock;
    SemaphoreHandle_t data_sem;
    SemaphoreHandle_t space_sem;
} psram_ringbuf_t;

static esp_err_t psram_rb_init(psram_ringbuf_t *rb, size_t capacity)
{
    memset(rb, 0, sizeof(*rb));
    rb->buf = heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rb->buf == NULL) {
        rb->buf = malloc(capacity);
    }
    ESP_RETURN_ON_FALSE(rb->buf != NULL, ESP_ERR_NO_MEM, TAG, "Ring buffer alloc failed");

    rb->capacity = capacity;
    rb->lock = xSemaphoreCreateMutex();
    rb->data_sem = xSemaphoreCreateBinary();
    rb->space_sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(rb->lock && rb->data_sem && rb->space_sem,
                        ESP_ERR_NO_MEM, TAG, "Ring buffer semaphores failed");
    return ESP_OK;
}

static void psram_rb_reset(psram_ringbuf_t *rb)
{
    xSemaphoreTake(rb->lock, portMAX_DELAY);
    rb->head = 0;
    rb->tail = 0;
    rb->used = 0;
    rb->eof = false;
    rb->aborted = false;
    xSemaphoreGive(rb->lock);
    xSemaphoreTake(rb->data_sem, 0);
    xSemaphoreGive(rb->space_sem);
}

static void psram_rb_abort(psram_ringbuf_t *rb)
{
    xSemaphoreTake(rb->lock, portMAX_DELAY);
    rb->aborted = true;
    xSemaphoreGive(rb->lock);
    xSemaphoreGive(rb->data_sem);
    xSemaphoreGive(rb->space_sem);
}

static void psram_rb_set_eof(psram_ringbuf_t *rb)
{
    xSemaphoreTake(rb->lock, portMAX_DELAY);
    rb->eof = true;
    xSemaphoreGive(rb->lock);
    xSemaphoreGive(rb->data_sem);
}

static size_t psram_rb_write(psram_ringbuf_t *rb, const uint8_t *src, size_t len)
{
    size_t written = 0;
    while (written < len) {
        xSemaphoreTake(rb->lock, portMAX_DELAY);
        if (rb->aborted) {
            xSemaphoreGive(rb->lock);
            break;
        }
        size_t free_space = rb->capacity - rb->used;
        if (free_space == 0) {
            xSemaphoreGive(rb->lock);
            xSemaphoreTake(rb->space_sem, pdMS_TO_TICKS(50));
            continue;
        }

        size_t to_copy = len - written;
        if (to_copy > free_space) {
            to_copy = free_space;
        }

        size_t first = rb->capacity - rb->head;
        if (first > to_copy) {
            first = to_copy;
        }
        memcpy(rb->buf + rb->head, src + written, first);
        if (to_copy > first) {
            memcpy(rb->buf, src + written + first, to_copy - first);
        }

        rb->head = (rb->head + to_copy) % rb->capacity;
        rb->used += to_copy;
        written += to_copy;

        xSemaphoreGive(rb->lock);
        xSemaphoreGive(rb->data_sem);
    }
    return written;
}

static size_t psram_rb_read(psram_ringbuf_t *rb, uint8_t *dst, size_t max_len, TickType_t timeout_ticks)
{
    while (true) {
        xSemaphoreTake(rb->lock, portMAX_DELAY);
        if (rb->aborted) {
            xSemaphoreGive(rb->lock);
            return 0;
        }
        if (rb->used > 0) {
            size_t to_copy = (max_len < rb->used) ? max_len : rb->used;
            size_t first = rb->capacity - rb->tail;
            if (first > to_copy) {
                first = to_copy;
            }
            memcpy(dst, rb->buf + rb->tail, first);
            if (to_copy > first) {
                memcpy(dst + first, rb->buf, to_copy - first);
            }
            rb->tail = (rb->tail + to_copy) % rb->capacity;
            rb->used -= to_copy;
            xSemaphoreGive(rb->lock);
            xSemaphoreGive(rb->space_sem);
            return to_copy;
        }
        if (rb->eof) {
            xSemaphoreGive(rb->lock);
            return 0;
        }
        xSemaphoreGive(rb->lock);

        if (xSemaphoreTake(rb->data_sem, timeout_ticks) != pdTRUE) {
            return 0;
        }
    }
}

static size_t psram_rb_read_exact(psram_ringbuf_t *rb, uint8_t *dst, size_t len)
{
    size_t got = 0;
    while (got < len) {
        size_t n = psram_rb_read(rb, dst + got, len - got, pdMS_TO_TICKS(100));
        if (n == 0) {
            xSemaphoreTake(rb->lock, portMAX_DELAY);
            bool done = rb->eof || rb->aborted;
            xSemaphoreGive(rb->lock);
            if (done) {
                break;
            }
            continue;
        }
        got += n;
    }
    return got;
}

static bool psram_rb_skip(psram_ringbuf_t *rb, size_t len)
{
    uint8_t scratch[256];
    size_t remaining = len;
    while (remaining > 0) {
        size_t chunk = (remaining < sizeof(scratch)) ? remaining : sizeof(scratch);
        if (psram_rb_read_exact(rb, scratch, chunk) != chunk) {
            return false;
        }
        remaining -= chunk;
    }
    return true;
}

/* ============================================================================
 * Player State & Commands
 * ============================================================================ */

typedef enum {
    CMD_PLAY = 0,
    CMD_PAUSE_RESUME,
    CMD_STOP,
    CMD_NEXT,
    CMD_PREV,
    CMD_SEEK_PERCENT,
} player_cmd_type_t;

typedef struct {
    player_cmd_type_t type;
    char path[AUDIO_PLAYER_MAX_PATH_LEN];
    uint8_t seek_pct;
} player_cmd_t;

typedef enum {
    TRACK_FMT_UNKNOWN = 0,
    TRACK_FMT_WAV,
    TRACK_FMT_MP3,
} track_format_t;

static psram_ringbuf_t s_rb;
static QueueHandle_t s_cmd_queue = NULL;
static SemaphoreHandle_t s_state_lock = NULL;
static SemaphoreHandle_t s_reader_start_sem = NULL;
static SemaphoreHandle_t s_reader_done_sem = NULL;

static bool s_initialized = false;
static bool s_reader_active = false;
static char s_reader_path[AUDIO_PLAYER_MAX_PATH_LEN];
static uint32_t s_reader_start_offset = 0;
static uint32_t s_reader_file_size = 0;

static char **s_playlist = NULL;
static size_t s_playlist_count = 0;

static audio_player_progress_t s_progress = {
    .state = AUDIO_PLAYER_STATE_STOPPED,
    .track_index = -1,
    .volume = 50,
    .muted = false,
    .shuffle = false,
    .repeat_mode = AUDIO_REPEAT_OFF,
};

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static track_format_t detect_format(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (dot == NULL) {
        return TRACK_FMT_UNKNOWN;
    }
    char ext[8] = {0};
    size_t len = strlen(dot);
    if (len >= sizeof(ext)) {
        return TRACK_FMT_UNKNOWN;
    }
    for (size_t i = 0; i < len; i++) {
        ext[i] = (char)tolower((unsigned char)dot[i]);
    }
    if (strcmp(ext, ".wav") == 0) {
        return TRACK_FMT_WAV;
    }
    if (strcmp(ext, ".mp3") == 0) {
        return TRACK_FMT_MP3;
    }
    return TRACK_FMT_UNKNOWN;
}

static void extract_title_from_path(const char *path, char *out_title, size_t max_len)
{
    const char *slash = strrchr(path, '/');
    const char *base = (slash != NULL) ? (slash + 1) : path;
    strlcpy(out_title, base, max_len);
    char *dot = strrchr(out_title, '.');
    if (dot != NULL && dot != out_title) {
        *dot = '\0';
    }
}

/* Quick ID3v2 TIT2 / TPE1 parser (ISO-8859-1 / UTF-8 frames) */
static void parse_id3v2_metadata(const char *path, char *out_title, size_t title_len,
                                 char *out_artist, size_t artist_len)
{
    extract_title_from_path(path, out_title, title_len);
    strlcpy(out_artist, "Unknown Artist", artist_len);

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return;
    }

    uint8_t hdr[10];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) || memcmp(hdr, "ID3", 3) != 0) {
        fclose(fp);
        return;
    }

    uint32_t tag_size = ((uint32_t)(hdr[6] & 0x7F) << 21) |
                        ((uint32_t)(hdr[7] & 0x7F) << 14) |
                        ((uint32_t)(hdr[8] & 0x7F) << 7) |
                        ((uint32_t)(hdr[9] & 0x7F));
    uint8_t ver_major = hdr[3];
    uint32_t pos = 0;

    while (pos + 10 < tag_size && pos < 65536) {
        uint8_t fhdr[10];
        if (fread(fhdr, 1, 10, fp) != 10) {
            break;
        }
        if (fhdr[0] == 0) {
            break;
        }
        uint32_t fsize = (ver_major == 4)
                             ? (((uint32_t)(fhdr[4] & 0x7F) << 21) |
                                ((uint32_t)(fhdr[5] & 0x7F) << 14) |
                                ((uint32_t)(fhdr[6] & 0x7F) << 7) |
                                ((uint32_t)(fhdr[7] & 0x7F)))
                             : (((uint32_t)fhdr[4] << 24) |
                                ((uint32_t)fhdr[5] << 16) |
                                ((uint32_t)fhdr[6] << 8) |
                                ((uint32_t)fhdr[7]));
        pos += 10 + fsize;
        if (fsize == 0 || fsize > 4096) {
            if (fseek(fp, (long)fsize, SEEK_CUR) != 0) {
                break;
            }
            continue;
        }

        bool is_tit2 = (memcmp(fhdr, "TIT2", 4) == 0);
        bool is_tpe1 = (memcmp(fhdr, "TPE1", 4) == 0);
        if (is_tit2 || is_tpe1) {
            uint8_t buf[128];
            size_t to_read = (fsize < sizeof(buf) - 1) ? fsize : (sizeof(buf) - 1);
            if (fread(buf, 1, to_read, fp) == to_read) {
                buf[to_read] = '\0';
                uint8_t enc = buf[0];
                if ((enc == 0 || enc == 3) && to_read > 1 && buf[1] != '\0') {
                    if (is_tit2) {
                        strlcpy(out_title, (const char *)(buf + 1), title_len);
                    } else {
                        strlcpy(out_artist, (const char *)(buf + 1), artist_len);
                    }
                }
            }
            if (fsize > to_read) {
                fseek(fp, (long)(fsize - to_read), SEEK_CUR);
            }
        } else {
            if (fseek(fp, (long)fsize, SEEK_CUR) != 0) {
                break;
            }
        }
    }

    fclose(fp);
}

static int32_t find_track_in_playlist_locked(const char *path)
{
    for (size_t i = 0; i < s_playlist_count; i++) {
        if (strcmp(s_playlist[i], path) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

/* ============================================================================
 * SD Reader Producer Task (Core 0 -> PSRAM Ring Buffer)
 * ============================================================================ */

static void sd_reader_task(void *arg)
{
    (void)arg;
    uint8_t *chunk = heap_caps_malloc(SD_READ_CHUNK_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (chunk == NULL) {
        chunk = malloc(SD_READ_CHUNK_SIZE);
    }
    assert(chunk != NULL);

    while (true) {
        xSemaphoreTake(s_reader_start_sem, portMAX_DELAY);

        FILE *fp = fopen(s_reader_path, "rb");
        if (fp == NULL) {
            ESP_LOGE(TAG, "Failed to open audio file: %s", s_reader_path);
            psram_rb_set_eof(&s_rb);
            xSemaphoreGive(s_reader_done_sem);
            continue;
        }

        if (s_reader_start_offset > 0) {
            fseek(fp, (long)s_reader_start_offset, SEEK_SET);
        }

        while (true) {
            size_t n = fread(chunk, 1, SD_READ_CHUNK_SIZE, fp);
            if (n == 0) {
                break;
            }
            size_t wrote = psram_rb_write(&s_rb, chunk, n);
            if (wrote < n) {
                break;
            }
        }

        fclose(fp);
        psram_rb_set_eof(&s_rb);
        xSemaphoreGive(s_reader_done_sem);
    }
}

static esp_err_t stream_start(const char *path, uint32_t start_offset, uint32_t *out_file_size)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        ESP_LOGE(TAG, "Track not found: %s", path);
        return ESP_ERR_NOT_FOUND;
    }

    if (s_reader_active) {
        psram_rb_abort(&s_rb);
        xSemaphoreTake(s_reader_done_sem, portMAX_DELAY);
        s_reader_active = false;
    }

    psram_rb_reset(&s_rb);
    strlcpy(s_reader_path, path, sizeof(s_reader_path));
    s_reader_start_offset = start_offset;
    s_reader_file_size = (uint32_t)st.st_size;
    if (out_file_size != NULL) {
        *out_file_size = s_reader_file_size;
    }

    xSemaphoreTake(s_reader_done_sem, 0);
    s_reader_active = true;
    xSemaphoreGive(s_reader_start_sem);
    return ESP_OK;
}

static void stream_stop(void)
{
    if (s_reader_active) {
        psram_rb_abort(&s_rb);
        xSemaphoreTake(s_reader_done_sem, portMAX_DELAY);
        s_reader_active = false;
    }
}

/* ============================================================================
 * Command Polling During Active Playback
 * ============================================================================ */

static bool poll_commands_during_playback(player_cmd_t *out_next_cmd)
{
    player_cmd_t cmd;
    while (xQueueReceive(s_cmd_queue, &cmd, 0) == pdTRUE) {
        if (cmd.type == CMD_PAUSE_RESUME) {
            xSemaphoreTake(s_state_lock, portMAX_DELAY);
            bool pausing = (s_progress.state == AUDIO_PLAYER_STATE_PLAYING);
            bool muted = s_progress.muted;
            s_progress.state = pausing ? AUDIO_PLAYER_STATE_PAUSED : AUDIO_PLAYER_STATE_PLAYING;
            xSemaphoreGive(s_state_lock);

            if (pausing) {
                watcher_codec_set_output_enable(false);
                ESP_LOGI(TAG, "Playback paused");

                while (true) {
                    if (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) == pdTRUE) {
                        if (cmd.type == CMD_PAUSE_RESUME) {
                            xSemaphoreTake(s_state_lock, portMAX_DELAY);
                            s_progress.state = AUDIO_PLAYER_STATE_PLAYING;
                            muted = s_progress.muted;
                            xSemaphoreGive(s_state_lock);
                            if (!muted) {
                                watcher_codec_set_output_enable(true);
                            }
                            ESP_LOGI(TAG, "Playback resumed");
                            break;
                        }
                        *out_next_cmd = cmd;
                        return true;
                    }
                }
            }
        } else {
            *out_next_cmd = cmd;
            return true;
        }
    }
    return false;
}

/* ============================================================================
 * WAV (16-bit PCM) Decoder + Core 1 DSP + Seeking
 * ============================================================================ */

static bool play_wav_stream(const char *path, uint8_t start_pct,
                            player_cmd_t *out_pending_cmd, bool *out_interrupted)
{
    *out_interrupted = false;

    uint8_t riff[12];
    if (psram_rb_read_exact(&s_rb, riff, sizeof(riff)) != sizeof(riff)) {
        return false;
    }
    if (memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0) {
        return false;
    }

    bool have_fmt = false;
    uint16_t audio_fmt = 0;
    uint16_t channels = 0;
    uint32_t sample_rate = 0;
    uint16_t bits_per_sample = 0;
    uint32_t data_size = 0;
    uint32_t header_offset = 12;

    while (true) {
        uint8_t chunk_hdr[8];
        if (psram_rb_read_exact(&s_rb, chunk_hdr, sizeof(chunk_hdr)) != sizeof(chunk_hdr)) {
            return false;
        }
        header_offset += 8;
        uint32_t chunk_size = read_le32(chunk_hdr + 4);

        if (memcmp(chunk_hdr, "fmt ", 4) == 0) {
            if (chunk_size < 16) {
                return false;
            }
            uint8_t fmt[16];
            if (psram_rb_read_exact(&s_rb, fmt, sizeof(fmt)) != sizeof(fmt)) {
                return false;
            }
            audio_fmt = read_le16(fmt + 0);
            channels = read_le16(fmt + 2);
            sample_rate = read_le32(fmt + 4);
            bits_per_sample = read_le16(fmt + 14);
            have_fmt = true;

            if (chunk_size > 16 && !psram_rb_skip(&s_rb, chunk_size - 16)) {
                return false;
            }
            header_offset += chunk_size;
        } else if (memcmp(chunk_hdr, "data", 4) == 0) {
            data_size = chunk_size;
            break;
        } else {
            if (!psram_rb_skip(&s_rb, chunk_size)) {
                return false;
            }
            header_offset += chunk_size;
        }

        if (chunk_size & 1U) {
            if (!psram_rb_skip(&s_rb, 1)) {
                return false;
            }
            header_offset += 1;
        }
    }

    if (!have_fmt || audio_fmt != 1 || bits_per_sample != 16 || (channels != 1 && channels != 2) || sample_rate == 0) {
        ESP_LOGE(TAG, "Unsupported WAV format");
        return false;
    }

    if (watcher_codec_configure(sample_rate, (uint8_t)bits_per_sample, (uint8_t)channels) != ESP_OK) {
        return false;
    }
    audio_dsp_set_sample_rate(sample_rate);

    uint32_t bytes_per_sec = sample_rate * channels * 2U;
    uint32_t duration_ms = (bytes_per_sec > 0)
                               ? (uint32_t)(((uint64_t)data_size * 1000ULL) / bytes_per_sec)
                               : 0;
    size_t frame_align = (size_t)channels * 2U;

    uint64_t bytes_played = 0;
    uint32_t bytes_remaining = data_size;

    /* Seek directly to byte offset if requested */
    if (start_pct > 0 && start_pct < 100 && data_size > frame_align) {
        uint32_t byte_off = (uint32_t)(((uint64_t)data_size * start_pct) / 100ULL);
        byte_off = (byte_off / (uint32_t)frame_align) * (uint32_t)frame_align;
        if (stream_start(path, header_offset + byte_off, NULL) == ESP_OK) {
            bytes_played = byte_off;
            bytes_remaining = (byte_off < data_size) ? (data_size - byte_off) : 0;
        }
    }

    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_progress.state = AUDIO_PLAYER_STATE_PLAYING;
    s_progress.sample_rate = sample_rate;
    s_progress.channels = (uint8_t)channels;
    s_progress.bitrate = bytes_per_sec * 8U;
    s_progress.duration_ms = duration_ms;
    s_progress.elapsed_ms = (uint32_t)((bytes_played * 1000ULL) / bytes_per_sec);
    snprintf(s_progress.codec_info, sizeof(s_progress.codec_info),
             "WAV · %.1f kHz 16-bit", (float)sample_rate / 1000.0f);
    bool muted = s_progress.muted;
    xSemaphoreGive(s_state_lock);

    if (!muted) {
        watcher_codec_set_output_enable(true);
    }

    uint8_t *pcm_buf = heap_caps_malloc(WAV_PCM_CHUNK_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pcm_buf == NULL) {
        pcm_buf = malloc(WAV_PCM_CHUNK_SIZE);
    }
    if (pcm_buf == NULL) {
        watcher_codec_set_output_enable(false);
        return false;
    }

    while (bytes_remaining > 0) {
        if (poll_commands_during_playback(out_pending_cmd)) {
            *out_interrupted = true;
            break;
        }

        size_t req = (bytes_remaining < WAV_PCM_CHUNK_SIZE) ? bytes_remaining : WAV_PCM_CHUNK_SIZE;
        size_t got = psram_rb_read(&s_rb, pcm_buf, req, pdMS_TO_TICKS(100));
        if (got == 0) {
            xSemaphoreTake(s_rb.lock, portMAX_DELAY);
            bool eof = s_rb.eof || s_rb.aborted;
            xSemaphoreGive(s_rb.lock);
            if (eof) {
                break;
            }
            continue;
        }

        size_t aligned = (got / frame_align) * frame_align;
        if (aligned > 0) {
            audio_dsp_process_pcm16((int16_t *)pcm_buf, aligned / frame_align, (uint8_t)channels);
            watcher_codec_write(pcm_buf, aligned);
            bytes_played += aligned;
            uint32_t elapsed = (uint32_t)((bytes_played * 1000ULL) / bytes_per_sec);
            xSemaphoreTake(s_state_lock, portMAX_DELAY);
            s_progress.elapsed_ms = elapsed;
            xSemaphoreGive(s_state_lock);
        }

        bytes_remaining = (got <= bytes_remaining) ? (bytes_remaining - (uint32_t)got) : 0;
    }

    free(pcm_buf);
    watcher_codec_set_output_enable(false);
    return true;
}

/* ============================================================================
 * MP3 Decoder + Core 1 DSP + Seeking
 * ============================================================================ */

static bool play_mp3_stream(const char *path, uint32_t file_size, uint8_t start_pct,
                            player_cmd_t *out_pending_cmd, bool *out_interrupted)
{
    *out_interrupted = false;

    void *dec = NULL;
    if (esp_mp3_dec_open(NULL, 0, &dec) != ESP_AUDIO_ERR_OK || dec == NULL) {
        ESP_LOGE(TAG, "esp_mp3_dec_open failed");
        return false;
    }

    uint8_t *in_buf = heap_caps_malloc(MP3_IN_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t out_cap = MP3_OUT_BUF_INIT_SIZE;
    uint8_t *out_buf = heap_caps_malloc(out_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (in_buf == NULL) {
        in_buf = malloc(MP3_IN_BUF_SIZE);
    }
    if (out_buf == NULL) {
        out_buf = malloc(out_cap);
    }
    if (in_buf == NULL || out_buf == NULL) {
        free(in_buf);
        free(out_buf);
        esp_mp3_dec_close(dec);
        return false;
    }

    size_t in_valid = psram_rb_read(&s_rb, in_buf, MP3_IN_BUF_SIZE, pdMS_TO_TICKS(500));
    uint32_t id3_bytes = 0;

    if (in_valid >= 10 && memcmp(in_buf, "ID3", 3) == 0) {
        uint32_t tag_size = ((uint32_t)(in_buf[6] & 0x7F) << 21) |
                            ((uint32_t)(in_buf[7] & 0x7F) << 14) |
                            ((uint32_t)(in_buf[8] & 0x7F) << 7) |
                            ((uint32_t)(in_buf[9] & 0x7F));
        id3_bytes = 10U + tag_size + ((in_buf[5] & 0x10U) ? 10U : 0U);
    }

    uint32_t audio_bytes = (file_size > id3_bytes) ? (file_size - id3_bytes) : file_size;
    uint32_t seek_offset_bytes = 0;

    if (start_pct > 0 && start_pct < 100 && audio_bytes > 4096) {
        seek_offset_bytes = (uint32_t)(((uint64_t)audio_bytes * start_pct) / 100ULL);
        stream_start(path, id3_bytes + seek_offset_bytes, NULL);
        in_valid = 0;
    } else if (id3_bytes > 0) {
        if (id3_bytes < in_valid) {
            memmove(in_buf, in_buf + id3_bytes, in_valid - id3_bytes);
            in_valid -= id3_bytes;
        } else {
            size_t rem_skip = id3_bytes - in_valid;
            in_valid = 0;
            if (!psram_rb_skip(&s_rb, rem_skip)) {
                free(in_buf);
                free(out_buf);
                esp_mp3_dec_close(dec);
                return false;
            }
        }
    }

    bool codec_ready = false;
    uint32_t cur_rate = 0;
    uint8_t cur_ch = 0;
    uint64_t pcm_frames_played = 0;
    uint32_t base_elapsed_ms = 0;
    bool stream_eof = false;

    while (true) {
        if (poll_commands_during_playback(out_pending_cmd)) {
            *out_interrupted = true;
            break;
        }

        if (!stream_eof && in_valid < MP3_IN_BUF_SIZE) {
            size_t n = psram_rb_read(&s_rb, in_buf + in_valid, MP3_IN_BUF_SIZE - in_valid, pdMS_TO_TICKS(50));
            if (n > 0) {
                in_valid += n;
            } else {
                xSemaphoreTake(s_rb.lock, portMAX_DELAY);
                stream_eof = s_rb.eof || s_rb.aborted;
                xSemaphoreGive(s_rb.lock);
            }
        }

        if (in_valid == 0) {
            if (stream_eof) {
                break;
            }
            continue;
        }

        esp_audio_dec_in_raw_t raw = {
            .buffer = in_buf,
            .len = (uint32_t)in_valid,
            .consumed = 0,
            .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
        };
        esp_audio_dec_out_frame_t frame = {
            .buffer = out_buf,
            .len = (uint32_t)out_cap,
            .needed_size = 0,
            .decoded_size = 0,
        };
        esp_audio_dec_info_t info = {0};

        esp_audio_err_t ret = esp_mp3_dec_decode(dec, &raw, &frame, &info);

        if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH && frame.needed_size > out_cap) {
            uint8_t *bigger = heap_caps_malloc(frame.needed_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (bigger == NULL) {
                bigger = malloc(frame.needed_size);
            }
            if (bigger == NULL) {
                break;
            }
            free(out_buf);
            out_buf = bigger;
            out_cap = frame.needed_size;
            continue;
        }

        if (raw.consumed > 0) {
            if (raw.consumed < in_valid) {
                memmove(in_buf, in_buf + raw.consumed, in_valid - raw.consumed);
                in_valid -= raw.consumed;
            } else {
                in_valid = 0;
            }
        } else if (ret != ESP_AUDIO_ERR_OK) {
            if (stream_eof) {
                break;
            }
            if (in_valid == MP3_IN_BUF_SIZE) {
                memmove(in_buf, in_buf + 1, in_valid - 1);
                in_valid--;
            }
            continue;
        }

        if (ret == ESP_AUDIO_ERR_OK && frame.decoded_size > 0 && info.sample_rate > 0 && info.channel > 0) {
            if (!codec_ready || cur_rate != info.sample_rate || cur_ch != info.channel) {
                if (watcher_codec_configure(info.sample_rate, 16, info.channel) != ESP_OK) {
                    break;
                }
                audio_dsp_set_sample_rate(info.sample_rate);
                cur_rate = info.sample_rate;
                cur_ch = info.channel;
                codec_ready = true;

                uint32_t bitrate_bps = (info.bitrate > 0 && info.bitrate < 1000U)
                                           ? (info.bitrate * 1000U)
                                           : info.bitrate;
                uint32_t est_duration_ms = 0;
                if (bitrate_bps > 0) {
                    est_duration_ms = (uint32_t)(((uint64_t)audio_bytes * 8000ULL) / bitrate_bps);
                    base_elapsed_ms = (uint32_t)(((uint64_t)seek_offset_bytes * 8000ULL) / bitrate_bps);
                }

                xSemaphoreTake(s_state_lock, portMAX_DELAY);
                s_progress.state = AUDIO_PLAYER_STATE_PLAYING;
                s_progress.sample_rate = cur_rate;
                s_progress.channels = cur_ch;
                s_progress.bitrate = bitrate_bps;
                s_progress.duration_ms = est_duration_ms;
                snprintf(s_progress.codec_info, sizeof(s_progress.codec_info),
                         "MP3 · %lu kbps", (unsigned long)(bitrate_bps / 1000U));
                bool muted = s_progress.muted;
                xSemaphoreGive(s_state_lock);

                if (!muted) {
                    watcher_codec_set_output_enable(true);
                }
            }

            uint32_t frames = frame.decoded_size / (cur_ch * 2U);
            audio_dsp_process_pcm16((int16_t *)out_buf, frames, cur_ch);
            watcher_codec_write(out_buf, frame.decoded_size);

            pcm_frames_played += frames;
            uint32_t elapsed = base_elapsed_ms + (uint32_t)((pcm_frames_played * 1000ULL) / cur_rate);

            xSemaphoreTake(s_state_lock, portMAX_DELAY);
            s_progress.elapsed_ms = elapsed;
            xSemaphoreGive(s_state_lock);
        }
    }

    watcher_codec_set_output_enable(false);
    free(in_buf);
    free(out_buf);
    esp_mp3_dec_close(dec);
    return codec_ready;
}

/* ============================================================================
 * Core 1 Audio Player Task
 * ============================================================================ */

static int32_t choose_next_index_locked(bool forward, bool natural_end)
{
    if (s_playlist_count == 0) {
        return -1;
    }
    int32_t cur = s_progress.track_index;
    if (natural_end && s_progress.repeat_mode == AUDIO_REPEAT_ONE && cur >= 0) {
        return cur;
    }
    if (s_progress.shuffle && s_playlist_count > 1) {
        int32_t next = (int32_t)(esp_random() % s_playlist_count);
        if (next == cur) {
            next = (int32_t)(((size_t)next + 1U) % s_playlist_count);
        }
        return next;
    }
    if (forward) {
        if (cur < 0) {
            return 0;
        }
        if ((size_t)(cur + 1) < s_playlist_count) {
            return cur + 1;
        }
        if (!natural_end || s_progress.repeat_mode == AUDIO_REPEAT_ALL) {
            return 0;
        }
        return -1;
    } else {
        return (cur <= 0) ? (int32_t)(s_playlist_count - 1U) : (cur - 1);
    }
}

static void audio_player_task(void *arg)
{
    (void)arg;
    player_cmd_t cmd;
    bool has_pending = false;

    while (true) {
        if (!has_pending) {
            if (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) {
                continue;
            }
        }
        has_pending = false;

        if (cmd.type == CMD_STOP) {
            stream_stop();
            watcher_codec_set_output_enable(false);
            xSemaphoreTake(s_state_lock, portMAX_DELAY);
            s_progress.state = AUDIO_PLAYER_STATE_STOPPED;
            s_progress.elapsed_ms = 0;
            xSemaphoreGive(s_state_lock);
            continue;
        }

        if (cmd.type == CMD_PAUSE_RESUME) {
            xSemaphoreTake(s_state_lock, portMAX_DELAY);
            bool can_start = (s_playlist_count > 0);
            size_t idx = (s_progress.track_index >= 0 && (size_t)s_progress.track_index < s_playlist_count)
                             ? (size_t)s_progress.track_index
                             : 0;
            if (can_start) {
                strlcpy(cmd.path, s_playlist[idx], sizeof(cmd.path));
            }
            xSemaphoreGive(s_state_lock);
            if (!can_start) {
                continue;
            }
            cmd.type = CMD_PLAY;
            cmd.seek_pct = 0;
        }

        if (cmd.type == CMD_NEXT || cmd.type == CMD_PREV) {
            xSemaphoreTake(s_state_lock, portMAX_DELAY);
            int32_t idx = choose_next_index_locked(cmd.type == CMD_NEXT, false);
            if (idx >= 0) {
                strlcpy(cmd.path, s_playlist[idx], sizeof(cmd.path));
            }
            xSemaphoreGive(s_state_lock);
            if (idx < 0) {
                continue;
            }
            cmd.type = CMD_PLAY;
            cmd.seek_pct = 0;
        }

        if (cmd.type == CMD_SEEK_PERCENT) {
            xSemaphoreTake(s_state_lock, portMAX_DELAY);
            bool have_track = (s_progress.track_path[0] != '\0');
            if (have_track) {
                strlcpy(cmd.path, s_progress.track_path, sizeof(cmd.path));
            }
            xSemaphoreGive(s_state_lock);
            if (!have_track) {
                continue;
            }
            cmd.type = CMD_PLAY;
        }

        if (cmd.type == CMD_PLAY) {
            track_format_t fmt = detect_format(cmd.path);
            if (fmt == TRACK_FMT_UNKNOWN) {
                ESP_LOGE(TAG, "Unsupported audio format: %s", cmd.path);
                continue;
            }

            char title[AUDIO_PLAYER_MAX_META_LEN];
            char artist[AUDIO_PLAYER_MAX_META_LEN];
            if (fmt == TRACK_FMT_MP3) {
                parse_id3v2_metadata(cmd.path, title, sizeof(title), artist, sizeof(artist));
            } else {
                extract_title_from_path(cmd.path, title, sizeof(title));
                strlcpy(artist, "PCM Audio", sizeof(artist));
            }

            uint32_t file_size = 0;
            if (stream_start(cmd.path, 0, &file_size) != ESP_OK) {
                continue;
            }

            xSemaphoreTake(s_state_lock, portMAX_DELAY);
            s_progress.state = AUDIO_PLAYER_STATE_PLAYING;
            strlcpy(s_progress.track_path, cmd.path, sizeof(s_progress.track_path));
            strlcpy(s_progress.title, title, sizeof(s_progress.title));
            strlcpy(s_progress.artist, artist, sizeof(s_progress.artist));
            s_progress.track_index = find_track_in_playlist_locked(cmd.path);
            if (cmd.seek_pct == 0) {
                s_progress.elapsed_ms = 0;
            }
            xSemaphoreGive(s_state_lock);

            ESP_LOGI(TAG, "Playing [%s] (%u%%): %s",
                     (fmt == TRACK_FMT_WAV) ? "WAV" : "MP3", cmd.seek_pct, cmd.path);

            player_cmd_t next_cmd;
            bool interrupted = false;

            if (fmt == TRACK_FMT_WAV) {
                play_wav_stream(cmd.path, cmd.seek_pct, &next_cmd, &interrupted);
            } else {
                play_mp3_stream(cmd.path, file_size, cmd.seek_pct, &next_cmd, &interrupted);
            }

            stream_stop();

            if (interrupted) {
                cmd = next_cmd;
                has_pending = true;
            } else {
                xSemaphoreTake(s_state_lock, portMAX_DELAY);
                int32_t next_idx = choose_next_index_locked(true, true);
                if (next_idx >= 0) {
                    cmd.type = CMD_PLAY;
                    cmd.seek_pct = 0;
                    strlcpy(cmd.path, s_playlist[next_idx], sizeof(cmd.path));
                    has_pending = true;
                } else {
                    s_progress.state = AUDIO_PLAYER_STATE_STOPPED;
                }
                xSemaphoreGive(s_state_lock);
            }
        }
    }
}

/* ============================================================================
 * Public Thread-Safe API
 * ============================================================================ */

esp_err_t audio_player_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    audio_dsp_init();
    ESP_RETURN_ON_ERROR(watcher_codec_init(), TAG, "Codec init failed");
    ESP_RETURN_ON_ERROR(psram_rb_init(&s_rb, PSRAM_RINGBUF_SIZE), TAG, "PSRAM ringbuf init failed");

    s_state_lock = xSemaphoreCreateMutex();
    s_cmd_queue = xQueueCreate(8, sizeof(player_cmd_t));
    s_reader_start_sem = xSemaphoreCreateBinary();
    s_reader_done_sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_state_lock && s_cmd_queue && s_reader_start_sem && s_reader_done_sem,
                        ESP_ERR_NO_MEM, TAG, "OS primitives alloc failed");

    BaseType_t ok1 = xTaskCreatePinnedToCore(sd_reader_task,
                                             "sd_reader",
                                             READER_TASK_STACK_SIZE,
                                             NULL,
                                             READER_TASK_PRIORITY,
                                             NULL,
                                             READER_TASK_CORE);
    BaseType_t ok2 = xTaskCreatePinnedToCore(audio_player_task,
                                             "audio_player",
                                             PLAYER_TASK_STACK_SIZE,
                                             NULL,
                                             PLAYER_TASK_PRIORITY,
                                             NULL,
                                             PLAYER_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok1 == pdPASS && ok2 == pdPASS, ESP_ERR_NO_MEM, TAG, "Task creation failed");

    s_initialized = true;
    ESP_LOGI(TAG, "Audio player ready (Core %d, 5-band EQ + Bass Boost, %u KB PSRAM ringbuf)",
             PLAYER_TASK_CORE, (unsigned)(PSRAM_RINGBUF_SIZE / 1024));
    return ESP_OK;
}

esp_err_t audio_player_set_playlist(const char *const *paths, size_t count)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");

    xSemaphoreTake(s_state_lock, portMAX_DELAY);

    if (s_playlist != NULL) {
        for (size_t i = 0; i < s_playlist_count; i++) {
            free(s_playlist[i]);
        }
        free(s_playlist);
        s_playlist = NULL;
        s_playlist_count = 0;
    }

    if (paths != NULL && count > 0) {
        s_playlist = heap_caps_calloc(count, sizeof(char *), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_playlist == NULL) {
            s_playlist = calloc(count, sizeof(char *));
        }
        if (s_playlist == NULL) {
            s_progress.playlist_count = 0;
            xSemaphoreGive(s_state_lock);
            return ESP_ERR_NO_MEM;
        }

        for (size_t i = 0; i < count; i++) {
            size_t len = strlen(paths[i]) + 1U;
            s_playlist[i] = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_playlist[i] == NULL) {
                s_playlist[i] = malloc(len);
            }
            if (s_playlist[i] == NULL) {
                s_playlist_count = i;
                break;
            }
            memcpy(s_playlist[i], paths[i], len);
            s_playlist_count = i + 1U;
        }
    }

    s_progress.playlist_count = (uint32_t)s_playlist_count;
    s_progress.track_index = (s_progress.track_path[0] != '\0')
                                 ? find_track_in_playlist_locked(s_progress.track_path)
                                 : -1;

    xSemaphoreGive(s_state_lock);
    return ESP_OK;
}

size_t audio_player_get_playlist_count(void)
{
    if (!s_initialized) {
        return 0;
    }
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    size_t n = s_playlist_count;
    xSemaphoreGive(s_state_lock);
    return n;
}

esp_err_t audio_player_get_playlist_item(size_t index, char *out_path, size_t max_len)
{
    ESP_RETURN_ON_FALSE(s_initialized && out_path != NULL && max_len > 0,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid arg");
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    if (index >= s_playlist_count) {
        xSemaphoreGive(s_state_lock);
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(out_path, s_playlist[index], max_len);
    xSemaphoreGive(s_state_lock);
    return ESP_OK;
}

static int cmp_asc(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int cmp_desc(const void *a, const void *b)
{
    return strcmp(*(const char *const *)b, *(const char *const *)a);
}

esp_err_t audio_player_sort_playlist(bool descending)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    if (s_playlist_count > 1) {
        qsort(s_playlist, s_playlist_count, sizeof(char *), descending ? cmp_desc : cmp_asc);
        if (s_progress.track_path[0] != '\0') {
            s_progress.track_index = find_track_in_playlist_locked(s_progress.track_path);
        }
    }
    xSemaphoreGive(s_state_lock);
    return ESP_OK;
}

esp_err_t audio_player_play(const char *path)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    ESP_RETURN_ON_FALSE(path != NULL && path[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "Invalid path");

    player_cmd_t cmd = { .type = CMD_PLAY, .seek_pct = 0 };
    strlcpy(cmd.path, path, sizeof(cmd.path));
    return (xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(100)) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t audio_player_play_index(size_t index)
{
    char path[AUDIO_PLAYER_MAX_PATH_LEN];
    ESP_RETURN_ON_ERROR(audio_player_get_playlist_item(index, path, sizeof(path)), TAG, "Invalid index");
    return audio_player_play(path);
}

esp_err_t audio_player_pause_resume(void)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    player_cmd_t cmd = { .type = CMD_PAUSE_RESUME };
    return (xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(100)) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t audio_player_stop(void)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    player_cmd_t cmd = { .type = CMD_STOP };
    return (xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(100)) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t audio_player_next(void)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    player_cmd_t cmd = { .type = CMD_NEXT };
    return (xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(100)) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t audio_player_prev(void)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    player_cmd_t cmd = { .type = CMD_PREV };
    return (xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(100)) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t audio_player_seek_percent(uint8_t percent)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    if (percent > 99) {
        percent = 99;
    }
    player_cmd_t cmd = { .type = CMD_SEEK_PERCENT, .seek_pct = percent };
    return (xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(100)) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t audio_player_set_volume(uint8_t volume)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    if (volume > 100) {
        volume = 100;
    }

    esp_err_t ret = watcher_codec_set_volume(volume);
    if (ret == ESP_OK) {
        xSemaphoreTake(s_state_lock, portMAX_DELAY);
        s_progress.volume = volume;
        if (volume > 0 && s_progress.muted) {
            s_progress.muted = false;
            bool playing = (s_progress.state == AUDIO_PLAYER_STATE_PLAYING);
            xSemaphoreGive(s_state_lock);
            if (playing) {
                watcher_codec_set_output_enable(true);
            }
            return ESP_OK;
        }
        xSemaphoreGive(s_state_lock);
    }
    return ret;
}

esp_err_t audio_player_set_mute(bool mute)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_progress.muted = mute;
    bool playing = (s_progress.state == AUDIO_PLAYER_STATE_PLAYING);
    xSemaphoreGive(s_state_lock);

    if (mute) {
        watcher_codec_set_output_enable(false);
    } else if (playing) {
        watcher_codec_set_output_enable(true);
    }
    return ESP_OK;
}

esp_err_t audio_player_toggle_mute(void)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    bool next_mute = !s_progress.muted;
    xSemaphoreGive(s_state_lock);
    return audio_player_set_mute(next_mute);
}

esp_err_t audio_player_set_shuffle(bool enable)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_progress.shuffle = enable;
    xSemaphoreGive(s_state_lock);
    return ESP_OK;
}

esp_err_t audio_player_cycle_repeat(void)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_progress.repeat_mode = (audio_repeat_mode_t)((s_progress.repeat_mode + 1) % 3);
    xSemaphoreGive(s_state_lock);
    return ESP_OK;
}

esp_err_t audio_player_get_progress(audio_player_progress_t *out_progress)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "Not initialized");
    ESP_RETURN_ON_FALSE(out_progress != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid argument");

    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    *out_progress = s_progress;
    xSemaphoreGive(s_state_lock);
    return ESP_OK;
}
