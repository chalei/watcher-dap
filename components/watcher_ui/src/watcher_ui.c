#include "watcher_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "audio_dsp.h"
#include "audio_player.h"
#include "watcher_board.h"
#include "wifi_upload.h"

static const char *TAG = "watcher_ui";

/* Color Palette (Dark Circular DAP Theme) */
#define COL_BG         lv_color_hex(0x0B0E14)
#define COL_CARD       lv_color_hex(0x161B26)
#define COL_CARD_HI    lv_color_hex(0x232C3D)
#define COL_ACCENT     lv_color_hex(0x38BDF8)
#define COL_GREEN      lv_color_hex(0x22C55E)
#define COL_AMBER      lv_color_hex(0xF59E0B)
#define COL_RED        lv_color_hex(0xEF4444)
#define COL_TEXT       lv_color_hex(0xF8FAFC)
#define COL_SUBTEXT    lv_color_hex(0x94A3B8)
#define COL_TRACK_BG   lv_color_hex(0x1E293B)

#define VOL_STEP_PCT            (5)
#define VOL_OVERLAY_TIMEOUT_US  (2500000LL)
#define BAT_SAMPLE_PERIOD_US    (15000000LL)
#define LOW_BATTERY_THRESHOLD   (15)

typedef enum {
    SCREEN_NOW_PLAYING = 0,
    SCREEN_LIBRARY,
    SCREEN_VOLUME,
    SCREEN_EQUALIZER,
    SCREEN_COUNT,
} ui_screen_id_t;

static lv_obj_t *s_screens[SCREEN_COUNT];
static ui_screen_id_t s_active_screen = SCREEN_NOW_PLAYING;
static bool s_vol_overlay_active = false;
static int64_t s_vol_overlay_deadline_us = 0;

/* Screen 1: Now Playing widgets */
static lv_obj_t *s_np_arc = NULL;
static lv_obj_t *s_np_vol_badge = NULL;
static lv_obj_t *s_np_bat_badge = NULL;
static lv_obj_t *s_np_title = NULL;
static lv_obj_t *s_np_artist = NULL;
static lv_obj_t *s_np_codec = NULL;
static lv_obj_t *s_np_elapsed = NULL;
static lv_obj_t *s_np_total = NULL;
static lv_obj_t *s_np_play_lbl = NULL;
static lv_obj_t *s_np_disc_icon = NULL;
static lv_obj_t *s_np_btn_shuf = NULL;
static lv_obj_t *s_np_btn_rep = NULL;
static lv_obj_t *s_np_rep_lbl = NULL;
static bool s_np_arc_dragging = false;

/* Screen 2: Music Library widgets */
static lv_obj_t *s_lib_header_lbl = NULL;
static lv_obj_t *s_lib_sort_lbl = NULL;
static lv_obj_t *s_lib_list = NULL;
static bool s_lib_sort_desc = false;
static int32_t s_lib_selected_idx = 0;
static int32_t s_lib_last_playing_idx = -2;

/* Screen 3: Volume & Quick Controls widgets */
static lv_obj_t *s_vol_arc = NULL;
static lv_obj_t *s_vol_num_lbl = NULL;
static lv_obj_t *s_vol_icon_lbl = NULL;
static lv_obj_t *s_vol_btn_mute = NULL;
static lv_obj_t *s_vol_btn_shuf = NULL;
static lv_obj_t *s_vol_btn_rep = NULL;
static lv_obj_t *s_vol_rep_lbl = NULL;
static lv_obj_t *s_vol_btn_wifi = NULL;
static bool s_vol_arc_dragging = false;
static void (*s_wifi_toggle_cb)(void) = NULL;

/* Screen 4: Equalizer & Sound Presets widgets */
static lv_obj_t *s_eq_preset_lbl = NULL;
static lv_obj_t *s_eq_sliders[AUDIO_DSP_NUM_BANDS];
static lv_obj_t *s_eq_val_lbls[AUDIO_DSP_NUM_BANDS];
static lv_obj_t *s_eq_bass_btn = NULL;
static lv_obj_t *s_eq_bass_lbl = NULL;

/* Cached telemetry */
static uint8_t s_battery_pct = 100;
static int64_t s_last_bat_read_us = 0;
static char s_last_track_path[AUDIO_PLAYER_MAX_PATH_LEN];

static const char *s_eq_freq_labels[AUDIO_DSP_NUM_BANDS] = {
    "60", "230", "910", "4k", "14k"
};

/* ============================================================================
 * SPD2010 4-Pixel X-Alignment Rounder (Required by Hardware QSPI Controller)
 * ============================================================================ */

static void spd2010_rounder_cb(lv_area_t *area)
{
    area->x1 = (area->x1 >> 2) << 2;
    area->x2 = ((area->x2 >> 2) << 2) + 3;
}

/* ============================================================================
 * Helpers
 * ============================================================================ */

static void format_time_mmss(uint32_t ms, char *buf, size_t len)
{
    uint32_t sec = ms / 1000U;
    snprintf(buf, len, "%02lu:%02lu", (unsigned long)(sec / 60U), (unsigned long)(sec % 60U));
}

static void show_screen(ui_screen_id_t target, lv_screen_load_anim_t anim)
{
    if (target >= SCREEN_COUNT || s_screens[target] == NULL) {
        return;
    }
    s_active_screen = target;
    if (target != SCREEN_VOLUME) {
        s_vol_overlay_active = false;
    }
    lv_screen_load_anim(s_screens[target], anim, 180, 0, false);
}

static void cycle_screen(void)
{
    ui_screen_id_t next = (ui_screen_id_t)((s_active_screen + 1) % SCREEN_COUNT);
    show_screen(next, LV_SCR_LOAD_ANIM_MOVE_LEFT);
}

static void style_circle_btn(lv_obj_t *btn, int32_t size, lv_color_t bg)
{
    lv_obj_set_size(btn, size, size);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
}

static void update_eq_widgets(void)
{
    audio_dsp_config_t cfg;
    audio_dsp_get_config(&cfg);

    if (s_eq_preset_lbl != NULL) {
        lv_label_set_text_fmt(s_eq_preset_lbl, "EQ: %s", audio_dsp_preset_name(cfg.preset));
    }
    for (int i = 0; i < AUDIO_DSP_NUM_BANDS; i++) {
        if (s_eq_sliders[i] != NULL) {
            lv_slider_set_value(s_eq_sliders[i], cfg.band_db[i], LV_ANIM_OFF);
        }
        if (s_eq_val_lbls[i] != NULL) {
            lv_label_set_text_fmt(s_eq_val_lbls[i], "%+d", cfg.band_db[i]);
        }
    }
    if (s_eq_bass_lbl != NULL && s_eq_bass_btn != NULL) {
        lv_label_set_text_fmt(s_eq_bass_lbl, "< BASS BOOST: %s >", cfg.bass_boost ? "ON" : "OFF");
        lv_obj_set_style_bg_color(s_eq_bass_btn, cfg.bass_boost ? COL_ACCENT : COL_CARD, 0);
        lv_obj_set_style_text_color(s_eq_bass_lbl, cfg.bass_boost ? COL_BG : COL_TEXT, 0);
    }
}

static void update_library_highlight(int32_t playing_idx)
{
    if (s_lib_list == NULL) {
        return;
    }
    uint32_t child_cnt = lv_obj_get_child_count(s_lib_list);
    if (child_cnt == 0) {
        return;
    }
    if (s_lib_selected_idx < 0) {
        s_lib_selected_idx = 0;
    }
    if ((uint32_t)s_lib_selected_idx >= child_cnt) {
        s_lib_selected_idx = (int32_t)child_cnt - 1;
    }

    for (uint32_t i = 0; i < child_cnt; i++) {
        lv_obj_t *row = lv_obj_get_child(s_lib_list, (int32_t)i);
        bool is_sel = ((int32_t)i == s_lib_selected_idx);
        bool is_play = ((int32_t)i == playing_idx);

        lv_obj_set_style_bg_color(row, is_sel ? COL_CARD_HI : COL_CARD, 0);
        lv_obj_set_style_border_width(row, is_sel ? 1 : 0, 0);
        lv_obj_set_style_border_color(row, COL_ACCENT, 0);

        lv_obj_t *icon = lv_obj_get_child(row, 0);
        lv_obj_t *lbl = lv_obj_get_child(row, 1);
        if (icon != NULL) {
            lv_label_set_text(icon, is_play ? LV_SYMBOL_AUDIO : LV_SYMBOL_PLAY);
            lv_obj_set_style_text_color(icon, is_play ? COL_GREEN : COL_SUBTEXT, 0);
        }
        if (lbl != NULL) {
            lv_obj_set_style_text_color(lbl, is_play ? COL_ACCENT : COL_TEXT, 0);
        }
    }

    lv_obj_t *sel_row = lv_obj_get_child(s_lib_list, s_lib_selected_idx);
    if (sel_row != NULL) {
        lv_obj_scroll_to_view(sel_row, LV_ANIM_ON);
    }
}

static void adjust_volume_delta(int delta, bool show_overlay_if_np)
{
    audio_player_progress_t prog;
    if (audio_player_get_progress(&prog) != ESP_OK) {
        return;
    }
    int next_vol = (int)prog.volume + delta;
    if (next_vol < 0) {
        next_vol = 0;
    } else if (next_vol > 100) {
        next_vol = 100;
    }
    audio_player_set_volume((uint8_t)next_vol);

    if (show_overlay_if_np && s_active_screen == SCREEN_NOW_PLAYING) {
        s_vol_overlay_active = true;
        s_vol_overlay_deadline_us = esp_timer_get_time() + VOL_OVERLAY_TIMEOUT_US;
        show_screen(SCREEN_VOLUME, LV_SCR_LOAD_ANIM_FADE_IN);
    } else if (s_vol_overlay_active && s_active_screen == SCREEN_VOLUME) {
        s_vol_overlay_deadline_us = esp_timer_get_time() + VOL_OVERLAY_TIMEOUT_US;
    }
}

/* ============================================================================
 * Screen 1 Callbacks (Now Playing)
 * ============================================================================ */

static void np_gesture_cb(lv_event_t *e)
{
    lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (dir == LV_DIR_LEFT) {
        audio_player_next();
    } else if (dir == LV_DIR_RIGHT) {
        audio_player_prev();
    } else if (dir == LV_DIR_TOP) {
        show_screen(SCREEN_LIBRARY, LV_SCR_LOAD_ANIM_MOVE_TOP);
    }
    (void)e;
}

static void np_arc_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *arc = lv_event_get_target(e);
    if (code == LV_EVENT_PRESSED) {
        s_np_arc_dragging = true;
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        int32_t val = lv_arc_get_value(arc);
        s_np_arc_dragging = false;
        audio_player_seek_percent((uint8_t)(val / 10));
    }
}

static void np_play_pause_cb(lv_event_t *e) { (void)e; audio_player_pause_resume(); }
static void np_prev_cb(lv_event_t *e)       { (void)e; audio_player_prev(); }
static void np_next_cb(lv_event_t *e)       { (void)e; audio_player_next(); }

static void np_shuffle_cb(lv_event_t *e)
{
    (void)e;
    audio_player_progress_t prog;
    if (audio_player_get_progress(&prog) == ESP_OK) {
        audio_player_set_shuffle(!prog.shuffle);
    }
}

static void np_repeat_cb(lv_event_t *e)
{
    (void)e;
    audio_player_cycle_repeat();
}

static void build_screen_now_playing(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    s_screens[SCREEN_NOW_PLAYING] = scr;
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(scr, np_gesture_cb, LV_EVENT_GESTURE, NULL);

    /* Outer draggable circular progress arc (0..1000 for smooth 0.1% steps) */
    s_np_arc = lv_arc_create(scr);
    lv_obj_set_size(s_np_arc, 396, 396);
    lv_obj_center(s_np_arc);
    lv_arc_set_range(s_np_arc, 0, 1000);
    lv_arc_set_value(s_np_arc, 0);
    lv_arc_set_bg_angles(s_np_arc, 135, 45);
    lv_obj_set_style_arc_width(s_np_arc, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_np_arc, 8, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_np_arc, COL_TRACK_BG, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_np_arc, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_np_arc, COL_TEXT, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_np_arc, 5, LV_PART_KNOB);
    lv_obj_add_event_cb(s_np_arc, np_arc_event_cb, LV_EVENT_ALL, NULL);

    /* Top VOL badge + subtle battery badge */
    s_np_vol_badge = lv_label_create(scr);
    lv_label_set_text(s_np_vol_badge, "VOL: 50%");
    lv_obj_set_style_text_font(s_np_vol_badge, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_np_vol_badge, COL_ACCENT, 0);
    lv_obj_align(s_np_vol_badge, LV_ALIGN_TOP_MID, 0, 26);

    s_np_bat_badge = lv_label_create(scr);
    lv_label_set_text(s_np_bat_badge, LV_SYMBOL_BATTERY_FULL " 100%");
    lv_obj_set_style_text_font(s_np_bat_badge, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_np_bat_badge, COL_SUBTEXT, 0);
    lv_obj_align(s_np_bat_badge, LV_ALIGN_TOP_MID, 0, 46);

    /* Center disc / artwork button (tap center = Play/Pause) */
    lv_obj_t *disc = lv_button_create(scr);
    style_circle_btn(disc, 118, COL_CARD);
    lv_obj_set_style_border_width(disc, 2, 0);
    lv_obj_set_style_border_color(disc, COL_ACCENT, 0);
    lv_obj_align(disc, LV_ALIGN_CENTER, 0, -56);
    lv_obj_add_event_cb(disc, np_play_pause_cb, LV_EVENT_CLICKED, NULL);

    s_np_disc_icon = lv_label_create(disc);
    lv_label_set_text(s_np_disc_icon, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_font(s_np_disc_icon, &lv_font_montserrat_36, 0);
    lv_obj_set_style_text_color(s_np_disc_icon, COL_ACCENT, 0);
    lv_obj_center(s_np_disc_icon);

    /* Track title, artist, codec/bitrate */
    s_np_title = lv_label_create(scr);
    lv_obj_set_width(s_np_title, 280);
    lv_label_set_long_mode(s_np_title, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(s_np_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_np_title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_np_title, COL_TEXT, 0);
    lv_label_set_text(s_np_title, "No Track Loaded");
    lv_obj_align(s_np_title, LV_ALIGN_CENTER, 0, 22);

    s_np_artist = lv_label_create(scr);
    lv_obj_set_width(s_np_artist, 250);
    lv_label_set_long_mode(s_np_artist, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_np_artist, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_np_artist, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_np_artist, COL_SUBTEXT, 0);
    lv_label_set_text(s_np_artist, "SenseCAP Watcher DAP");
    lv_obj_align(s_np_artist, LV_ALIGN_CENTER, 0, 48);

    s_np_codec = lv_label_create(scr);
    lv_obj_set_style_text_font(s_np_codec, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_np_codec, COL_ACCENT, 0);
    lv_label_set_text(s_np_codec, "READY");
    lv_obj_align(s_np_codec, LV_ALIGN_CENTER, 0, 68);

    /* Elapsed / Total timestamps */
    s_np_elapsed = lv_label_create(scr);
    lv_label_set_text(s_np_elapsed, "00:00");
    lv_obj_set_style_text_font(s_np_elapsed, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_np_elapsed, COL_SUBTEXT, 0);
    lv_obj_align(s_np_elapsed, LV_ALIGN_CENTER, -110, 86);

    s_np_total = lv_label_create(scr);
    lv_label_set_text(s_np_total, "00:00");
    lv_obj_set_style_text_font(s_np_total, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_np_total, COL_SUBTEXT, 0);
    lv_obj_align(s_np_total, LV_ALIGN_CENTER, 110, 86);

    /* Bottom control row: Shuffle, Prev, Play/Pause, Next, Repeat */
    lv_obj_t *row = lv_obj_create(scr);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, 270, 56);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(row, LV_ALIGN_BOTTOM_MID, 0, -52);

    s_np_btn_shuf = lv_button_create(row);
    style_circle_btn(s_np_btn_shuf, 40, COL_CARD);
    lv_obj_add_event_cb(s_np_btn_shuf, np_shuffle_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *shuf_l = lv_label_create(s_np_btn_shuf);
    lv_label_set_text(shuf_l, LV_SYMBOL_SHUFFLE);
    lv_obj_set_style_text_color(shuf_l, COL_SUBTEXT, 0);
    lv_obj_center(shuf_l);

    lv_obj_t *btn_prev = lv_button_create(row);
    style_circle_btn(btn_prev, 44, COL_CARD);
    lv_obj_add_event_cb(btn_prev, np_prev_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *prev_l = lv_label_create(btn_prev);
    lv_label_set_text(prev_l, LV_SYMBOL_PREV);
    lv_obj_set_style_text_color(prev_l, COL_TEXT, 0);
    lv_obj_center(prev_l);

    lv_obj_t *btn_play = lv_button_create(row);
    style_circle_btn(btn_play, 54, COL_ACCENT);
    lv_obj_add_event_cb(btn_play, np_play_pause_cb, LV_EVENT_CLICKED, NULL);
    s_np_play_lbl = lv_label_create(btn_play);
    lv_label_set_text(s_np_play_lbl, LV_SYMBOL_PLAY);
    lv_obj_set_style_text_font(s_np_play_lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_np_play_lbl, COL_BG, 0);
    lv_obj_center(s_np_play_lbl);

    lv_obj_t *btn_next = lv_button_create(row);
    style_circle_btn(btn_next, 44, COL_CARD);
    lv_obj_add_event_cb(btn_next, np_next_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *next_l = lv_label_create(btn_next);
    lv_label_set_text(next_l, LV_SYMBOL_NEXT);
    lv_obj_set_style_text_color(next_l, COL_TEXT, 0);
    lv_obj_center(next_l);

    s_np_btn_rep = lv_button_create(row);
    style_circle_btn(s_np_btn_rep, 40, COL_CARD);
    lv_obj_add_event_cb(s_np_btn_rep, np_repeat_cb, LV_EVENT_CLICKED, NULL);
    s_np_rep_lbl = lv_label_create(s_np_btn_rep);
    lv_label_set_text(s_np_rep_lbl, LV_SYMBOL_LOOP);
    lv_obj_set_style_text_color(s_np_rep_lbl, COL_SUBTEXT, 0);
    lv_obj_center(s_np_rep_lbl);

    /* Subtle swipe-up hint */
    lv_obj_t *hint = lv_label_create(scr);
    lv_label_set_text(hint, LV_SYMBOL_UP " LIBRARY");
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(hint, COL_SUBTEXT, 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -24);
}

/* ============================================================================
 * Screen 2 Callbacks & Builder (Music Library)
 * ============================================================================ */

static void lib_gesture_cb(lv_event_t *e)
{
    lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (dir == LV_DIR_RIGHT) {
        show_screen(SCREEN_NOW_PLAYING, LV_SCR_LOAD_ANIM_MOVE_RIGHT);
    }
    (void)e;
}

static void lib_track_click_cb(lv_event_t *e)
{
    int32_t idx = (int32_t)(intptr_t)lv_event_get_user_data(e);
    s_lib_selected_idx = idx;
    audio_player_play_index((size_t)idx);
    update_library_highlight(idx);
}

static void rebuild_library_list_locked(void)
{
    if (s_lib_list == NULL) {
        return;
    }
    lv_obj_clean(s_lib_list);

    size_t count = audio_player_get_playlist_count();
    lv_label_set_text_fmt(s_lib_header_lbl, "MUSIC LIBRARY (%u Tracks)", (unsigned)count);

    char path[AUDIO_PLAYER_MAX_PATH_LEN];
    for (size_t i = 0; i < count; i++) {
        if (audio_player_get_playlist_item(i, path, sizeof(path)) != ESP_OK) {
            continue;
        }
        const char *slash = strrchr(path, '/');
        const char *base = (slash != NULL) ? (slash + 1) : path;

        lv_obj_t *row = lv_button_create(s_lib_list);
        lv_obj_set_size(row, lv_pct(100), 42);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_bg_color(row, COL_CARD, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 12, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 10, 0);
        lv_obj_add_event_cb(row, lib_track_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *icon = lv_label_create(row);
        lv_label_set_text(icon, LV_SYMBOL_PLAY);
        lv_obj_set_style_text_font(icon, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(icon, COL_SUBTEXT, 0);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, base);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_flex_grow(lbl, 1);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
    }

    audio_player_progress_t prog;
    int32_t playing = (audio_player_get_progress(&prog) == ESP_OK) ? prog.track_index : -1;
    s_lib_last_playing_idx = playing;
    update_library_highlight(playing);
}

static void lib_sort_cb(lv_event_t *e)
{
    (void)e;
    s_lib_sort_desc = !s_lib_sort_desc;
    audio_player_sort_playlist(s_lib_sort_desc);
    lv_label_set_text(s_lib_sort_lbl, s_lib_sort_desc ? LV_SYMBOL_DOWN " Z-A" : LV_SYMBOL_UP " A-Z");
    rebuild_library_list_locked();
}

static void build_screen_library(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    s_screens[SCREEN_LIBRARY] = scr;
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(scr, lib_gesture_cb, LV_EVENT_GESTURE, NULL);

    /* Top header + sort toggle */
    s_lib_header_lbl = lv_label_create(scr);
    lv_label_set_text(s_lib_header_lbl, "MUSIC LIBRARY (0 Tracks)");
    lv_obj_set_style_text_font(s_lib_header_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lib_header_lbl, COL_ACCENT, 0);
    lv_obj_align(s_lib_header_lbl, LV_ALIGN_TOP_MID, 0, 34);

    lv_obj_t *sort_btn = lv_button_create(scr);
    lv_obj_set_size(sort_btn, 76, 26);
    lv_obj_set_style_radius(sort_btn, 13, 0);
    lv_obj_set_style_bg_color(sort_btn, COL_CARD, 0);
    lv_obj_set_style_shadow_width(sort_btn, 0, 0);
    lv_obj_align(sort_btn, LV_ALIGN_TOP_MID, 0, 60);
    lv_obj_add_event_cb(sort_btn, lib_sort_cb, LV_EVENT_CLICKED, NULL);

    s_lib_sort_lbl = lv_label_create(sort_btn);
    lv_label_set_text(s_lib_sort_lbl, LV_SYMBOL_UP " A-Z");
    lv_obj_set_style_text_font(s_lib_sort_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_lib_sort_lbl, COL_TEXT, 0);
    lv_obj_center(s_lib_sort_lbl);

    /* Scrollable track list inside circular safe zone */
    s_lib_list = lv_obj_create(scr);
    lv_obj_set_size(s_lib_list, 300, 236);
    lv_obj_align(s_lib_list, LV_ALIGN_CENTER, 0, 18);
    lv_obj_set_style_bg_opa(s_lib_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_lib_list, 0, 0);
    lv_obj_set_style_pad_all(s_lib_list, 4, 0);
    lv_obj_set_style_pad_row(s_lib_list, 6, 0);
    lv_obj_set_flex_flow(s_lib_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_lib_list, LV_DIR_VER);

    lv_obj_t *hint = lv_label_create(scr);
    lv_label_set_text(hint, LV_SYMBOL_RIGHT " NOW PLAYING");
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(hint, COL_SUBTEXT, 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -24);
}

/* ============================================================================
 * Screen 3 Callbacks & Builder (Volume & Quick Controls)
 * ============================================================================ */

static void vol_gesture_cb(lv_event_t *e)
{
    lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (dir == LV_DIR_RIGHT) {
        show_screen(SCREEN_NOW_PLAYING, LV_SCR_LOAD_ANIM_MOVE_RIGHT);
    } else if (dir == LV_DIR_LEFT) {
        show_screen(SCREEN_EQUALIZER, LV_SCR_LOAD_ANIM_MOVE_LEFT);
    }
    (void)e;
}

static void vol_arc_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *arc = lv_event_get_target(e);
    if (code == LV_EVENT_PRESSED) {
        s_vol_arc_dragging = true;
    } else if (code == LV_EVENT_VALUE_CHANGED) {
        int32_t v = lv_arc_get_value(arc);
        audio_player_set_volume((uint8_t)v);
        lv_label_set_text_fmt(s_vol_num_lbl, "%ld%%", (long)v);
        if (s_vol_overlay_active) {
            s_vol_overlay_deadline_us = esp_timer_get_time() + VOL_OVERLAY_TIMEOUT_US;
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_vol_arc_dragging = false;
    }
}

static void vol_mute_cb(lv_event_t *e)  { (void)e; audio_player_toggle_mute(); }
static void vol_eq_cb(lv_event_t *e)    { (void)e; show_screen(SCREEN_EQUALIZER, LV_SCR_LOAD_ANIM_MOVE_LEFT); }
static void vol_wifi_cb(lv_event_t *e)  { (void)e; if (s_wifi_toggle_cb) { s_wifi_toggle_cb(); } }

static void build_screen_volume(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    s_screens[SCREEN_VOLUME] = scr;
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(scr, vol_gesture_cb, LV_EVENT_GESTURE, NULL);

    /* Radial tick-mark scale around outer rim */
    lv_obj_t *scale = lv_scale_create(scr);
    lv_obj_set_size(scale, 384, 384);
    lv_obj_center(scale);
    lv_scale_set_mode(scale, LV_SCALE_MODE_ROUND_INNER);
    lv_scale_set_range(scale, 0, 100);
    lv_scale_set_total_tick_count(scale, 21);
    lv_scale_set_major_tick_every(scale, 5);
    lv_scale_set_label_show(scale, false);
    lv_scale_set_angle_range(scale, 240);
    lv_scale_set_rotation(scale, 150);
    lv_obj_set_style_arc_opa(scale, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_line_color(scale, COL_SUBTEXT, LV_PART_ITEMS);
    lv_obj_set_style_line_color(scale, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_length(scale, 8, LV_PART_ITEMS);
    lv_obj_set_style_length(scale, 14, LV_PART_INDICATOR);
    lv_obj_remove_flag(scale, LV_OBJ_FLAG_CLICKABLE);

    /* Interactive volume arc */
    s_vol_arc = lv_arc_create(scr);
    lv_obj_set_size(s_vol_arc, 344, 344);
    lv_obj_center(s_vol_arc);
    lv_arc_set_range(s_vol_arc, 0, 100);
    lv_arc_set_value(s_vol_arc, 50);
    lv_arc_set_bg_angles(s_vol_arc, 150, 30);
    lv_obj_set_style_arc_width(s_vol_arc, 12, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_vol_arc, 12, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_vol_arc, COL_TRACK_BG, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_vol_arc, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_vol_arc, COL_TEXT, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_vol_arc, 6, LV_PART_KNOB);
    lv_obj_add_event_cb(s_vol_arc, vol_arc_event_cb, LV_EVENT_ALL, NULL);

    /* Speaker icon + large numeric readout */
    s_vol_icon_lbl = lv_label_create(scr);
    lv_label_set_text(s_vol_icon_lbl, LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_font(s_vol_icon_lbl, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_vol_icon_lbl, COL_ACCENT, 0);
    lv_obj_align(s_vol_icon_lbl, LV_ALIGN_CENTER, 0, -76);

    s_vol_num_lbl = lv_label_create(scr);
    lv_label_set_text(s_vol_num_lbl, "50%");
    lv_obj_set_style_text_font(s_vol_num_lbl, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(s_vol_num_lbl, COL_TEXT, 0);
    lv_obj_align(s_vol_num_lbl, LV_ALIGN_CENTER, 0, -24);

    /* Quick toggle row: Mute, Shuffle, Repeat, EQ, Wi-Fi Upload */
    lv_obj_t *row = lv_obj_create(scr);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, 268, 50);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(row, LV_ALIGN_CENTER, 0, 52);

    s_vol_btn_mute = lv_button_create(row);
    style_circle_btn(s_vol_btn_mute, 44, COL_CARD);
    lv_obj_add_event_cb(s_vol_btn_mute, vol_mute_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *mute_l = lv_label_create(s_vol_btn_mute);
    lv_label_set_text(mute_l, LV_SYMBOL_MUTE);
    lv_obj_set_style_text_color(mute_l, COL_TEXT, 0);
    lv_obj_center(mute_l);

    s_vol_btn_shuf = lv_button_create(row);
    style_circle_btn(s_vol_btn_shuf, 44, COL_CARD);
    lv_obj_add_event_cb(s_vol_btn_shuf, np_shuffle_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *shuf_l = lv_label_create(s_vol_btn_shuf);
    lv_label_set_text(shuf_l, LV_SYMBOL_SHUFFLE);
    lv_obj_set_style_text_color(shuf_l, COL_TEXT, 0);
    lv_obj_center(shuf_l);

    s_vol_btn_rep = lv_button_create(row);
    style_circle_btn(s_vol_btn_rep, 44, COL_CARD);
    lv_obj_add_event_cb(s_vol_btn_rep, np_repeat_cb, LV_EVENT_CLICKED, NULL);
    s_vol_rep_lbl = lv_label_create(s_vol_btn_rep);
    lv_label_set_text(s_vol_rep_lbl, LV_SYMBOL_LOOP);
    lv_obj_set_style_text_color(s_vol_rep_lbl, COL_TEXT, 0);
    lv_obj_center(s_vol_rep_lbl);

    lv_obj_t *btn_eq = lv_button_create(row);
    style_circle_btn(btn_eq, 44, COL_CARD);
    lv_obj_add_event_cb(btn_eq, vol_eq_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *eq_l = lv_label_create(btn_eq);
    lv_label_set_text(eq_l, "EQ");
    lv_obj_set_style_text_font(eq_l, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(eq_l, COL_ACCENT, 0);
    lv_obj_center(eq_l);

    s_vol_btn_wifi = lv_button_create(row);
    style_circle_btn(s_vol_btn_wifi, 44, COL_CARD);
    lv_obj_add_event_cb(s_vol_btn_wifi, vol_wifi_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *wifi_l = lv_label_create(s_vol_btn_wifi);
    lv_label_set_text(wifi_l, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_color(wifi_l, COL_TEXT, 0);
    lv_obj_center(wifi_l);

    /* Static speaker status pill */
    lv_obj_t *pill = lv_obj_create(scr);
    lv_obj_set_size(pill, 230, 28);
    lv_obj_set_style_radius(pill, 14, 0);
    lv_obj_set_style_bg_color(pill, COL_CARD, 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_border_color(pill, COL_TRACK_BG, 0);
    lv_obj_set_style_pad_all(pill, 0, 0);
    lv_obj_align(pill, LV_ALIGN_BOTTOM_MID, 0, -52);

    lv_obj_t *pill_lbl = lv_label_create(pill);
    lv_label_set_text(pill_lbl, "INTERNAL SPEAKER (8 ohm 1W)");
    lv_obj_set_style_text_font(pill_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(pill_lbl, COL_SUBTEXT, 0);
    lv_obj_center(pill_lbl);
}

/* ============================================================================
 * Screen 4 Callbacks & Builder (Equalizer & Sound Presets)
 * ============================================================================ */

static void eq_gesture_cb(lv_event_t *e)
{
    lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (dir == LV_DIR_RIGHT) {
        show_screen(SCREEN_VOLUME, LV_SCR_LOAD_ANIM_MOVE_RIGHT);
    }
    (void)e;
}

static void eq_slider_cb(lv_event_t *e)
{
    uint8_t band = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    lv_obj_t *sl = lv_event_get_target(e);
    int8_t db = (int8_t)lv_slider_get_value(sl);
    audio_dsp_set_band_gain(band, db);
    update_eq_widgets();
}

static void eq_bass_cb(lv_event_t *e)
{
    (void)e;
    audio_dsp_config_t cfg;
    audio_dsp_get_config(&cfg);
    audio_dsp_set_bass_boost(!cfg.bass_boost);
    update_eq_widgets();
}

static void eq_next_preset_cb(lv_event_t *e)
{
    (void)e;
    audio_dsp_config_t cfg;
    audio_dsp_get_config(&cfg);
    audio_eq_preset_t next = (cfg.preset >= AUDIO_EQ_PRESET_COUNT)
                                 ? AUDIO_EQ_PRESET_FLAT
                                 : (audio_eq_preset_t)((cfg.preset + 1) % AUDIO_EQ_PRESET_COUNT);
    audio_dsp_apply_preset(next);
    update_eq_widgets();
}

static void build_screen_equalizer(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    s_screens[SCREEN_EQUALIZER] = scr;
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(scr, eq_gesture_cb, LV_EVENT_GESTURE, NULL);

    /* Top header showing active preset name */
    s_eq_preset_lbl = lv_label_create(scr);
    lv_label_set_text(s_eq_preset_lbl, "EQ: FLAT");
    lv_obj_set_style_text_font(s_eq_preset_lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_eq_preset_lbl, COL_ACCENT, 0);
    lv_obj_align(s_eq_preset_lbl, LV_ALIGN_TOP_MID, 0, 34);

    /* 5 vertical touch-draggable sliders */
    lv_obj_t *bands_row = lv_obj_create(scr);
    lv_obj_remove_style_all(bands_row);
    lv_obj_set_size(bands_row, 290, 200);
    lv_obj_set_flex_flow(bands_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bands_row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(bands_row, LV_ALIGN_CENTER, 0, -6);

    for (int i = 0; i < AUDIO_DSP_NUM_BANDS; i++) {
        lv_obj_t *col = lv_obj_create(bands_row);
        lv_obj_remove_style_all(col);
        lv_obj_set_size(col, 50, 196);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(col, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        s_eq_val_lbls[i] = lv_label_create(col);
        lv_label_set_text(s_eq_val_lbls[i], "+0");
        lv_obj_set_style_text_font(s_eq_val_lbls[i], &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(s_eq_val_lbls[i], COL_SUBTEXT, 0);

        lv_obj_t *sl = lv_slider_create(col);
        s_eq_sliders[i] = sl;
        lv_obj_set_size(sl, 14, 142);
        lv_slider_set_range(sl, AUDIO_DSP_MIN_DB, AUDIO_DSP_MAX_DB);
        lv_slider_set_value(sl, 0, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(sl, COL_TRACK_BG, LV_PART_MAIN);
        lv_obj_set_style_bg_color(sl, COL_ACCENT, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(sl, COL_TEXT, LV_PART_KNOB);
        lv_obj_set_style_pad_all(sl, 4, LV_PART_KNOB);
        lv_obj_add_event_cb(sl, eq_slider_cb, LV_EVENT_VALUE_CHANGED, (void *)(uintptr_t)i);

        lv_obj_t *fl = lv_label_create(col);
        lv_label_set_text(fl, s_eq_freq_labels[i]);
        lv_obj_set_style_text_font(fl, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(fl, COL_TEXT, 0);
    }

    /* Bottom Bass Boost toggle + Preset selector */
    s_eq_bass_btn = lv_button_create(scr);
    lv_obj_set_size(s_eq_bass_btn, 210, 32);
    lv_obj_set_style_radius(s_eq_bass_btn, 16, 0);
    lv_obj_set_style_bg_color(s_eq_bass_btn, COL_CARD, 0);
    lv_obj_set_style_shadow_width(s_eq_bass_btn, 0, 0);
    lv_obj_align(s_eq_bass_btn, LV_ALIGN_BOTTOM_MID, 0, -68);
    lv_obj_add_event_cb(s_eq_bass_btn, eq_bass_cb, LV_EVENT_CLICKED, NULL);

    s_eq_bass_lbl = lv_label_create(s_eq_bass_btn);
    lv_label_set_text(s_eq_bass_lbl, "< BASS BOOST: OFF >");
    lv_obj_set_style_text_font(s_eq_bass_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_eq_bass_lbl, COL_TEXT, 0);
    lv_obj_center(s_eq_bass_lbl);

    lv_obj_t *preset_btn = lv_button_create(scr);
    lv_obj_set_size(preset_btn, 130, 28);
    lv_obj_set_style_radius(preset_btn, 14, 0);
    lv_obj_set_style_bg_color(preset_btn, COL_CARD_HI, 0);
    lv_obj_set_style_shadow_width(preset_btn, 0, 0);
    lv_obj_align(preset_btn, LV_ALIGN_BOTTOM_MID, 0, -32);
    lv_obj_add_event_cb(preset_btn, eq_next_preset_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *p_lbl = lv_label_create(preset_btn);
    lv_label_set_text(p_lbl, "NEXT PRESET " LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_font(p_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(p_lbl, COL_ACCENT, 0);
    lv_obj_center(p_lbl);

    update_eq_widgets();
}

/* ============================================================================
 * Rotary Encoder K1 Dispatcher (Context-Sensitive + Global 3s Power-Off)
 * ============================================================================ */

static void on_encoder_event(watcher_enc_event_t ev, void *user_ctx)
{
    (void)user_ctx;

    /* Global safety rule: 3s long press from ANY screen powers off cleanly */
    if (ev == WATCHER_ENC_EVENT_BTN_LONG_3S) {
        audio_player_stop();
        watcher_board_power_off();
        return;
    }

    if (!lvgl_port_lock(100)) {
        return;
    }

    if (ev == WATCHER_ENC_EVENT_BTN_DOUBLE) {
        cycle_screen();
        lvgl_port_unlock();
        return;
    }

    switch (s_active_screen) {
    case SCREEN_NOW_PLAYING:
        if (ev == WATCHER_ENC_EVENT_ROTATE_CW) {
            adjust_volume_delta(VOL_STEP_PCT, true);
        } else if (ev == WATCHER_ENC_EVENT_ROTATE_CCW) {
            adjust_volume_delta(-VOL_STEP_PCT, true);
        } else if (ev == WATCHER_ENC_EVENT_BTN_SHORT) {
            audio_player_pause_resume();
        }
        break;

    case SCREEN_LIBRARY:
        if (ev == WATCHER_ENC_EVENT_ROTATE_CW) {
            s_lib_selected_idx++;
            update_library_highlight(s_lib_last_playing_idx);
        } else if (ev == WATCHER_ENC_EVENT_ROTATE_CCW) {
            if (s_lib_selected_idx > 0) {
                s_lib_selected_idx--;
            }
            update_library_highlight(s_lib_last_playing_idx);
        } else if (ev == WATCHER_ENC_EVENT_BTN_SHORT) {
            if (audio_player_get_playlist_count() > 0) {
                audio_player_play_index((size_t)s_lib_selected_idx);
            }
        }
        break;

    case SCREEN_VOLUME:
        if (ev == WATCHER_ENC_EVENT_ROTATE_CW) {
            adjust_volume_delta(VOL_STEP_PCT, false);
        } else if (ev == WATCHER_ENC_EVENT_ROTATE_CCW) {
            adjust_volume_delta(-VOL_STEP_PCT, false);
        } else if (ev == WATCHER_ENC_EVENT_BTN_SHORT) {
            audio_player_toggle_mute();
        }
        break;

    case SCREEN_EQUALIZER:
        if (ev == WATCHER_ENC_EVENT_ROTATE_CW || ev == WATCHER_ENC_EVENT_ROTATE_CCW) {
            audio_dsp_config_t cfg;
            audio_dsp_get_config(&cfg);
            int cur = (cfg.preset >= AUDIO_EQ_PRESET_COUNT) ? 0 : (int)cfg.preset;
            int next = (ev == WATCHER_ENC_EVENT_ROTATE_CW)
                           ? ((cur + 1) % AUDIO_EQ_PRESET_COUNT)
                           : ((cur + AUDIO_EQ_PRESET_COUNT - 1) % AUDIO_EQ_PRESET_COUNT);
            audio_dsp_apply_preset((audio_eq_preset_t)next);
            update_eq_widgets();
        } else if (ev == WATCHER_ENC_EVENT_BTN_SHORT) {
            audio_dsp_config_t cfg;
            audio_dsp_get_config(&cfg);
            audio_dsp_set_bass_boost(!cfg.bass_boost);
            update_eq_widgets();
        }
        break;

    default:
        break;
    }

    lvgl_port_unlock();
}

/* ============================================================================
 * Periodic UI / Battery / RGB LED Refresh Timer (250 ms)
 * ============================================================================ */

static void ui_refresh_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    int64_t now_us = esp_timer_get_time();

    /* Transient Volume overlay auto-return to Now Playing */
    if (s_vol_overlay_active && s_active_screen == SCREEN_VOLUME &&
        now_us >= s_vol_overlay_deadline_us) {
        s_vol_overlay_active = false;
        show_screen(SCREEN_NOW_PLAYING, LV_SCR_LOAD_ANIM_FADE_IN);
    }

    /* Periodic Battery ADC sample (enables P17 only during read) */
    if (s_last_bat_read_us == 0 || (now_us - s_last_bat_read_us) >= BAT_SAMPLE_PERIOD_US) {
        uint16_t mv = 0;
        uint8_t pct = s_battery_pct;
        if (watcher_battery_read(&mv, &pct) == ESP_OK) {
            s_battery_pct = pct;
        }
        s_last_bat_read_us = now_us;
    }

    audio_player_progress_t prog;
    if (audio_player_get_progress(&prog) != ESP_OK) {
        return;
    }

    /* Update WS2813-Mini RGB LED: Red = low battery, Green = playing, Amber = paused/stopped */
    if (s_battery_pct <= LOW_BATTERY_THRESHOLD) {
        watcher_rgb_set(32, 0, 0);
    } else if (prog.state == AUDIO_PLAYER_STATE_PLAYING) {
        watcher_rgb_set(0, 28, 0);
    } else {
        watcher_rgb_set(30, 14, 0);
    }

    /* Update Screen 1: Now Playing */
    lv_label_set_text_fmt(s_np_vol_badge, prog.muted ? "VOL: MUTE" : "VOL: %u%%", prog.volume);
    const char *bat_sym = (s_battery_pct > 75) ? LV_SYMBOL_BATTERY_FULL :
                          (s_battery_pct > 50) ? LV_SYMBOL_BATTERY_3 :
                          (s_battery_pct > 25) ? LV_SYMBOL_BATTERY_2 :
                          (s_battery_pct > 15) ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
    lv_label_set_text_fmt(s_np_bat_badge, "%s %u%%", bat_sym, s_battery_pct);
    lv_obj_set_style_text_color(s_np_bat_badge,
                                (s_battery_pct <= LOW_BATTERY_THRESHOLD) ? COL_RED : COL_SUBTEXT, 0);

    if (prog.track_path[0] == '\0' && wifi_upload_is_running()) {
        lv_label_set_text(s_np_title, "Wi-Fi Upload Ready");
        lv_label_set_text(s_np_artist, "WiFi: " WIFI_UPLOAD_AP_SSID " / " WIFI_UPLOAD_AP_PASS);
        lv_label_set_text(s_np_codec, WIFI_UPLOAD_URL);
    } else {
        if (strcmp(s_last_track_path, prog.track_path) != 0) {
            strlcpy(s_last_track_path, prog.track_path, sizeof(s_last_track_path));
            lv_label_set_text(s_np_title, prog.title[0] ? prog.title : "No Track");
            lv_label_set_text(s_np_artist, prog.artist[0] ? prog.artist : "Unknown Artist");
        }
        if (prog.codec_info[0] != '\0') {
            lv_label_set_text(s_np_codec, prog.codec_info);
        }
    }

    char t_el[12], t_tot[12];
    format_time_mmss(prog.elapsed_ms, t_el, sizeof(t_el));
    format_time_mmss(prog.duration_ms, t_tot, sizeof(t_tot));
    lv_label_set_text(s_np_elapsed, t_el);
    lv_label_set_text(s_np_total, t_tot);

    if (!s_np_arc_dragging) {
        int32_t permille = (prog.duration_ms > 0)
                               ? (int32_t)(((uint64_t)prog.elapsed_ms * 1000ULL) / prog.duration_ms)
                               : 0;
        if (permille > 1000) {
            permille = 1000;
        }
        lv_arc_set_value(s_np_arc, permille);
    }

    bool playing = (prog.state == AUDIO_PLAYER_STATE_PLAYING);
    lv_label_set_text(s_np_play_lbl, playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    lv_obj_set_style_text_color(s_np_disc_icon, playing ? COL_GREEN : COL_ACCENT, 0);

    lv_obj_set_style_bg_color(s_np_btn_shuf, prog.shuffle ? COL_ACCENT : COL_CARD, 0);
    lv_obj_set_style_bg_color(s_np_btn_rep, (prog.repeat_mode != AUDIO_REPEAT_OFF) ? COL_ACCENT : COL_CARD, 0);
    lv_label_set_text(s_np_rep_lbl, (prog.repeat_mode == AUDIO_REPEAT_ONE) ? "1" : LV_SYMBOL_LOOP);

    /* Update Screen 2 highlight if active track changed */
    if (s_lib_last_playing_idx != prog.track_index) {
        s_lib_last_playing_idx = prog.track_index;
        update_library_highlight(prog.track_index);
    }

    /* Update Screen 3: Volume & Quick Controls */
    if (!s_vol_arc_dragging) {
        lv_arc_set_value(s_vol_arc, prog.volume);
    }
    lv_label_set_text_fmt(s_vol_num_lbl, prog.muted ? "MUTE" : "%u%%", prog.volume);
    lv_label_set_text(s_vol_icon_lbl, prog.muted ? LV_SYMBOL_MUTE : LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_bg_color(s_vol_btn_mute, prog.muted ? COL_RED : COL_CARD, 0);
    lv_obj_set_style_bg_color(s_vol_btn_shuf, prog.shuffle ? COL_ACCENT : COL_CARD, 0);
    lv_obj_set_style_bg_color(s_vol_btn_rep, (prog.repeat_mode != AUDIO_REPEAT_OFF) ? COL_ACCENT : COL_CARD, 0);
    lv_label_set_text(s_vol_rep_lbl, (prog.repeat_mode == AUDIO_REPEAT_ONE) ? "1" : LV_SYMBOL_LOOP);
    if (s_vol_btn_wifi != NULL) {
        lv_obj_set_style_bg_color(s_vol_btn_wifi, wifi_upload_is_running() ? COL_GREEN : COL_CARD, 0);
    }
}

/* ============================================================================
 * Public Init
 * ============================================================================ */

esp_err_t watcher_ui_init(void)
{
    ESP_RETURN_ON_ERROR(watcher_battery_init(), TAG, "Battery ADC init failed");
    ESP_RETURN_ON_ERROR(watcher_rgb_init(), TAG, "RGB LED init failed");

    esp_lcd_panel_io_handle_t lcd_io = NULL;
    esp_lcd_panel_handle_t lcd_panel = NULL;
    ESP_RETURN_ON_ERROR(watcher_display_init(&lcd_io, &lcd_panel), TAG, "Display init failed");

    esp_lcd_touch_handle_t tp_handle = NULL;
    ESP_RETURN_ON_ERROR(watcher_touch_init(&tp_handle), TAG, "Touch init failed");

    /* Pin LVGL task to Core 0 so Core 1 stays dedicated to audio_player + DSP */
    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_cfg.task_affinity = 0;
    lvgl_cfg.task_priority = 4;
    lvgl_cfg.task_stack = 8192;
    ESP_RETURN_ON_ERROR(lvgl_port_init(&lvgl_cfg), TAG, "lvgl_port_init failed");

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = lcd_io,
        .panel_handle = lcd_panel,
        .buffer_size = WATCHER_LCD_H_RES * 40,
        .double_buffer = true,
        .hres = WATCHER_LCD_H_RES,
        .vres = WATCHER_LCD_V_RES,
        .monochrome = false,
        .rotation = {
            .swap_xy = false,
            .mirror_x = false,
            .mirror_y = false,
        },
        .rounder_cb = spd2010_rounder_cb,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .flags = {
            .buff_dma = false,
            .buff_spiram = true,
            .swap_bytes = true,
        },
    };
    lv_display_t *disp = lvgl_port_add_disp(&disp_cfg);
    ESP_RETURN_ON_FALSE(disp != NULL, ESP_FAIL, TAG, "lvgl_port_add_disp failed");

    const lvgl_port_touch_cfg_t touch_cfg = {
        .disp = disp,
        .handle = tp_handle,
    };
    lv_indev_t *touch_indev = lvgl_port_add_touch(&touch_cfg);
    ESP_RETURN_ON_FALSE(touch_indev != NULL, ESP_FAIL, TAG, "lvgl_port_add_touch failed");

    if (lvgl_port_lock(0)) {
        build_screen_now_playing();
        build_screen_library();
        build_screen_volume();
        build_screen_equalizer();
        lv_screen_load(s_screens[SCREEN_NOW_PLAYING]);
        lv_timer_create(ui_refresh_timer_cb, 250, NULL);
        lvgl_port_unlock();
    }

    ESP_RETURN_ON_ERROR(watcher_display_set_brightness(80), TAG, "Backlight set failed");
    ESP_RETURN_ON_ERROR(watcher_encoder_init(on_encoder_event, NULL), TAG, "Encoder init failed");

    ESP_LOGI(TAG, "4-screen circular LVGL UI ready (412x412, Core 0)");
    return ESP_OK;
}

void watcher_ui_refresh_playlist(void)
{
    if (lvgl_port_lock(200)) {
        rebuild_library_list_locked();
        lvgl_port_unlock();
    }
}

void watcher_ui_set_wifi_toggle_cb(void (*cb)(void))
{
    s_wifi_toggle_cb = cb;
}
