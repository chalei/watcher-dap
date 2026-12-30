#include "wifi_upload.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "audio_player.h"
#include "watcher_board.h"

static const char *TAG = "wifi_upload";

static bool s_net_inited = false;
static bool s_running = false;
static esp_netif_t *s_ap_netif = NULL;
static httpd_handle_t s_httpd = NULL;
static char s_music_dir[128] = "/flash/music";
static char s_mount_point[64] = "/flash";
static wifi_upload_change_cb_t s_on_change = NULL;

/* ============================================================================
 * Embedded Web UI (Dark Theme, Drag & Drop MP3/WAV Uploader + Player Controls)
 * ============================================================================ */

static const char INDEX_HTML[] =
"<!DOCTYPE html><html lang='en'><head><meta charset='UTF-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>Watcher DAP — Wi-Fi Upload</title>"
"<style>"
"*{box-sizing:border-box;font-family:-apple-system,BlinkMacSystemFont,sans-serif}"
"body{margin:0;padding:16px;background:#0b0e14;color:#f8fafc;max-width:640px;margin:auto}"
"h1{font-size:20px;margin:0 0 4px;color:#38bdf8}"
".sub{font-size:13px;color:#94a3b8;margin-bottom:16px}"
".card{background:#161b26;border:1px solid #1e293b;border-radius:14px;padding:16px;margin-bottom:14px}"
".drop{display:block;width:100%;border:2px dashed #38bdf8;border-radius:12px;padding:28px 16px;text-align:center;cursor:pointer;background:#0f172a;transition:background .15s,border-color .15s}"
".drop:hover,.drop.over{background:#172554;border-color:#7dd3fc}"
".drop b{display:block;font-size:15px;margin-bottom:6px}"
"input[type=file]{display:none}"
".bar{height:8px;background:#1e293b;border-radius:4px;overflow:hidden;margin-top:12px}"
".fill{height:100%;width:0;background:#38bdf8;transition:width .15s}"
".row{display:flex;align-items:center;justify-content:space-between;gap:8px;padding:10px 0;border-bottom:1px solid #1e293b}"
".row:last-child{border-bottom:none}"
".name{font-size:14px;word-break:break-all;flex:1}"
".sz{font-size:12px;color:#94a3b8;white-space:nowrap}"
"button{border:none;border-radius:8px;padding:7px 12px;font-size:13px;font-weight:600;cursor:pointer}"
".b-play{background:#38bdf8;color:#0b0e14}"
".b-del{background:#ef4444;color:#fff}"
".b-ctrl{background:#232c3d;color:#f8fafc;flex:1;padding:10px}"
".ctrls{display:flex;gap:8px}"
"#status{font-size:13px;color:#94a3b8;margin-top:8px;min-height:18px}"
"</style></head><body>"
"<h1>Watcher DAP</h1>"
"<div class='sub' id='storage'>Loading storage...</div>"
"<div class='card'>"
"<label class='drop' for='fileInput' id='dropZone'>"
"<b>Tap or Drop .MP3 / .WAV files here</b>"
"<span style='font-size:12px;color:#94a3b8'>Uploads directly to active Watcher storage</span>"
"<input id='fileInput' type='file' accept='.mp3,.wav,audio/mpeg,audio/wav' multiple>"
"</label>"
"<div class='bar'><div class='fill' id='prog'></div></div>"
"<div id='status'></div>"
"</div>"
"<div class='card ctrls'>"
"<button class='b-ctrl' onclick=\"ctrl('prev')\">&#9198; Prev</button>"
"<button class='b-ctrl' onclick=\"ctrl('pause')\">&#9199; Play / Pause</button>"
"<button class='b-ctrl' onclick=\"ctrl('next')\">&#9197; Next</button>"
"</div>"
"<div class='card'><b style='font-size:14px;color:#38bdf8'>Tracks on Device</b><div id='list' style='margin-top:8px'></div></div>"
"<script>"
"const fi=document.getElementById('fileInput'),st=document.getElementById('status'),pg=document.getElementById('prog');"
"async function refresh(){"
" const r=await fetch('/api/files');const d=await r.json();"
" document.getElementById('storage').textContent=d.storage+' — '+d.free_mb.toFixed(1)+' MB free / '+d.total_mb.toFixed(1)+' MB total';"
" const list=document.getElementById('list');list.innerHTML='';"
" if(!d.tracks.length){list.innerHTML='<div class=sub>No tracks yet. Upload an MP3 or WAV above!</div>';return;}"
" d.tracks.forEach(t=>{"
"  const row=document.createElement('div');row.className='row';"
"  row.innerHTML='<div class=name>'+t.name+'</div><div class=sz>'+(t.size/1048576).toFixed(2)+' MB</div>'"
"   +'<button class=b-play onclick=\"playIdx('+t.index+')\">Play</button>'"
"   +'<button class=b-del onclick=\"delFile(\\''+encodeURIComponent(t.name)+'\\')\">Del</button>';"
"  list.appendChild(row);"
" });"
"}"
"function uploadOne(file){return new Promise((res,rej)=>{"
" const x=new XMLHttpRequest();"
" x.open('POST','/upload?name='+encodeURIComponent(file.name));"
" x.upload.onprogress=e=>{if(e.lengthComputable){pg.style.width=(e.loaded*100/e.total).toFixed(0)+'%';}};"
" x.onload=()=>x.status===200?res():rej(x.responseText||'Upload failed');"
" x.onerror=()=>rej('Network error');"
" st.textContent='Uploading '+file.name+'...';"
" x.send(file);"
"});}"
"async function handleFiles(files){"
" for(const f of files){try{pg.style.width='0%';await uploadOne(f);st.textContent='Uploaded '+f.name;}catch(e){st.textContent='Error: '+e;}}"
" pg.style.width='100%';refresh();"
"}"
"fi.onchange=()=>handleFiles(fi.files);"
"const dz=document.getElementById('dropZone');"
"dz.ondragover=e=>{e.preventDefault();dz.classList.add('over');};"
"dz.ondragleave=()=>dz.classList.remove('over');"
"dz.ondrop=e=>{e.preventDefault();dz.classList.remove('over');handleFiles(e.dataTransfer.files);};"
"async function playIdx(i){await fetch('/api/play?index='+i,{method:'POST'});st.textContent='Playing track #'+(i+1);}"
"async function delFile(n){await fetch('/api/files?name='+n,{method:'DELETE'});refresh();}"
"async function ctrl(c){await fetch('/api/ctrl?cmd='+c,{method:'POST'});}"
"refresh();"
"</script></body></html>";

/* ============================================================================
 * URL Decode & Filename Sanitization
 * ============================================================================ */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t dst_len)
{
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < dst_len; i++) {
        if (src[i] == '%' && src[i + 1] && src[i + 2]) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[j++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        } else if (src[i] == '+') {
            dst[j++] = ' ';
            continue;
        }
        dst[j++] = src[i];
    }
    dst[j] = '\0';
}

static bool sanitize_audio_filename(const char *raw, char *out_name, size_t max_len)
{
    char decoded[128];
    url_decode(raw, decoded, sizeof(decoded));

    /* Strip any directory components */
    const char *base = decoded;
    const char *s1 = strrchr(base, '/');
    if (s1) base = s1 + 1;
    const char *s2 = strrchr(base, '\\');
    if (s2) base = s2 + 1;

    if (base[0] == '\0' || base[0] == '.') {
        return false;
    }

    size_t j = 0;
    for (size_t i = 0; base[i] != '\0' && j + 1 < max_len; i++) {
        unsigned char c = (unsigned char)base[i];
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            out_name[j++] = '_';
        } else {
            out_name[j++] = (char)c;
        }
    }
    out_name[j] = '\0';

    const char *dot = strrchr(out_name, '.');
    if (dot == NULL) {
        return false;
    }
    char ext[8] = {0};
    size_t elen = strlen(dot);
    if (elen >= sizeof(ext)) {
        return false;
    }
    for (size_t i = 0; i < elen; i++) {
        ext[i] = (char)tolower((unsigned char)dot[i]);
    }
    return (strcmp(ext, ".mp3") == 0) || (strcmp(ext, ".wav") == 0);
}

/* ============================================================================
 * HTTP Handlers
 * ============================================================================ */

static esp_err_t handle_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_list_files(httpd_req_t *req)
{
    uint64_t total = 0, free_b = 0;
    watcher_storage_get_space(s_mount_point, &total, &free_b);

    httpd_resp_set_type(req, "application/json");
    char hdr[192];
    const char *label = (strcmp(s_mount_point, WATCHER_SD_MOUNT_POINT) == 0)
                            ? "MicroSD (/sdcard/music)"
                            : "Internal Flash (/flash/music)";
    snprintf(hdr, sizeof(hdr),
             "{\"storage\":\"%s\",\"free_mb\":%.2f,\"total_mb\":%.2f,\"tracks\":[",
             label,
             (double)free_b / (1048576.0),
             (double)total / (1048576.0));
    httpd_resp_sendstr_chunk(req, hdr);

    size_t count = audio_player_get_playlist_count();
    char path[AUDIO_PLAYER_MAX_PATH_LEN];
    char item_json[384];
    for (size_t i = 0; i < count; i++) {
        if (audio_player_get_playlist_item(i, path, sizeof(path)) != ESP_OK) {
            continue;
        }
        struct stat st;
        unsigned long sz = (stat(path, &st) == 0) ? (unsigned long)st.st_size : 0UL;
        const char *slash = strrchr(path, '/');
        const char *name = (slash != NULL) ? (slash + 1) : path;

        /* Escape quotes/backslashes minimally in filename */
        char esc[128];
        size_t k = 0;
        for (size_t c = 0; name[c] != '\0' && k + 2 < sizeof(esc); c++) {
            if (name[c] == '"' || name[c] == '\\') {
                esc[k++] = '\\';
            }
            esc[k++] = name[c];
        }
        esc[k] = '\0';

        snprintf(item_json, sizeof(item_json),
                 "%s{\"index\":%u,\"name\":\"%s\",\"size\":%lu}",
                 (i > 0) ? "," : "", (unsigned)i, esc, sz);
        httpd_resp_sendstr_chunk(req, item_json);
    }

    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t handle_upload(httpd_req_t *req)
{
    if (req->content_len <= 0) {
        ESP_LOGW(TAG, "Upload rejected: content_len=%d", req->content_len);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty file or missing Content-Length");
        return ESP_FAIL;
    }

    char query[256] = {0};
    char raw_name[192] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", raw_name, sizeof(raw_name)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ?name= parameter");
        return ESP_FAIL;
    }

    char clean_name[128];
    if (!sanitize_audio_filename(raw_name, clean_name, sizeof(clean_name))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Only .mp3 and .wav files are supported");
        return ESP_FAIL;
    }

    char full_path[AUDIO_PLAYER_MAX_PATH_LEN];
    int n = snprintf(full_path, sizeof(full_path), "%s/%s", s_music_dir, clean_name);
    if (n < 0 || n >= (int)sizeof(full_path)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Filename too long");
        return ESP_FAIL;
    }

    /* Check free space before writing */
    uint64_t total_sp = 0, free_sp = 0;
    if (watcher_storage_get_space(s_mount_point, &total_sp, &free_sp) == ESP_OK &&
        (uint64_t)req->content_len + 65536ULL > free_sp) {
        ESP_LOGE(TAG, "Not enough space: need %d bytes, free %llu bytes",
                 req->content_len, (unsigned long long)free_sp);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Not enough free storage");
        return ESP_FAIL;
    }

    /* Pause/stop playback if writing to internal flash so SPI flash writes don't starve audio */
    if (strcmp(s_mount_point, WATCHER_FLASH_MOUNT_POINT) == 0) {
        audio_player_stop();
    }

    ESP_LOGI(TAG, "Receiving upload: %s (%d bytes)", full_path, req->content_len);

    FILE *fp = fopen(full_path, "wb");
    if (fp == NULL) {
        ESP_LOGE(TAG, "Failed to open %s for writing", full_path);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to create file");
        return ESP_FAIL;
    }

    /* Use internal RAM buffer for safe, fast SPI flash & SD writes */
    uint8_t *buf = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = malloc(4096);
    }
    if (buf == NULL) {
        fclose(fp);
        unlink(full_path);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }

    int remaining = req->content_len;
    int total_written = 0;
    int yield_accum = 0;
    bool write_ok = true;

    while (remaining > 0) {
        int to_read = (remaining < 4096) ? remaining : 4096;
        int received = httpd_req_recv(req, (char *)buf, to_read);
        if (received <= 0) {
            if (received == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            ESP_LOGE(TAG, "httpd_req_recv error (%d) at %d/%d bytes",
                     received, total_written, req->content_len);
            write_ok = false;
            break;
        }
        if (fwrite(buf, 1, (size_t)received, fp) != (size_t)received) {
            ESP_LOGE(TAG, "fwrite failed at %d/%d bytes", total_written, req->content_len);
            write_ok = false;
            break;
        }
        remaining -= received;
        total_written += received;
        yield_accum += received;

        /* Yield briefly every 16 KB so LVGL/Wi-Fi/WDT stay responsive during flash erases */
        if (yield_accum >= 16384) {
            yield_accum = 0;
            vTaskDelay(1);
        }
    }

    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    free(buf);

    if (!write_ok || total_written != req->content_len) {
        unlink(full_path);
        ESP_LOGE(TAG, "Upload aborted/incomplete (%d/%d bytes); removed %s",
                 total_written, req->content_len, full_path);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Upload incomplete");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Upload complete: %s (%d bytes)", full_path, total_written);
    if (s_on_change != NULL) {
        s_on_change();
    }

    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "OK");
}

static esp_err_t handle_delete_file(httpd_req_t *req)
{
    char query[192] = {0};
    char raw_name[128] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", raw_name, sizeof(raw_name)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ?name=");
        return ESP_FAIL;
    }

    char clean_name[128];
    if (!sanitize_audio_filename(raw_name, clean_name, sizeof(clean_name))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
        return ESP_FAIL;
    }

    char full_path[AUDIO_PLAYER_MAX_PATH_LEN];
    snprintf(full_path, sizeof(full_path), "%s/%s", s_music_dir, clean_name);

    /* Stop playback if the file being deleted is currently playing */
    audio_player_progress_t prog;
    if (audio_player_get_progress(&prog) == ESP_OK &&
        strcmp(prog.track_path, full_path) == 0) {
        audio_player_stop();
    }

    if (unlink(full_path) != 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Deleted track: %s", full_path);
    if (s_on_change != NULL) {
        s_on_change();
    }
    return httpd_resp_sendstr(req, "OK");
}

static esp_err_t handle_play(httpd_req_t *req)
{
    char query[64] = {0};
    char idx_str[16] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "index", idx_str, sizeof(idx_str)) == ESP_OK) {
        size_t idx = (size_t)atoi(idx_str);
        audio_player_play_index(idx);
    }
    return httpd_resp_sendstr(req, "OK");
}

static esp_err_t handle_ctrl(httpd_req_t *req)
{
    char query[64] = {0};
    char cmd[16] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "cmd", cmd, sizeof(cmd)) == ESP_OK) {
        if (strcmp(cmd, "pause") == 0) {
            audio_player_pause_resume();
        } else if (strcmp(cmd, "next") == 0) {
            audio_player_next();
        } else if (strcmp(cmd, "prev") == 0) {
            audio_player_prev();
        }
    }
    return httpd_resp_sendstr(req, "OK");
}

/* ============================================================================
 * Public Wi-Fi SoftAP + HTTP Server Control
 * ============================================================================ */

esp_err_t wifi_upload_start(const char *music_dir,
                            const char *mount_point,
                            wifi_upload_change_cb_t on_change)
{
    if (s_running) {
        return ESP_OK;
    }

    if (music_dir != NULL) {
        strlcpy(s_music_dir, music_dir, sizeof(s_music_dir));
    }
    if (mount_point != NULL) {
        strlcpy(s_mount_point, mount_point, sizeof(s_mount_point));
    }
    s_on_change = on_change;

    if (!s_net_inited) {
        esp_err_t nvs_ret = nvs_flash_init();
        if (nvs_ret == ESP_ERR_NVS_NO_FREE_PAGES || nvs_ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "NVS erase failed");
            nvs_ret = nvs_flash_init();
        }
        ESP_RETURN_ON_ERROR(nvs_ret, TAG, "NVS init failed");
        ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init failed");
        esp_err_t ev_ret = esp_event_loop_create_default();
        if (ev_ret != ESP_OK && ev_ret != ESP_ERR_INVALID_STATE) {
            return ev_ret;
        }
        s_ap_netif = esp_netif_create_default_wifi_ap();
        ESP_RETURN_ON_FALSE(s_ap_netif != NULL, ESP_FAIL, TAG, "Failed to create Wi-Fi AP netif");

        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "esp_wifi_init failed");
        s_net_inited = true;
    }

    wifi_config_t ap_cfg = {
        .ap = {
            .ssid = WIFI_UPLOAD_AP_SSID,
            .ssid_len = sizeof(WIFI_UPLOAD_AP_SSID) - 1,
            .password = WIFI_UPLOAD_AP_PASS,
            .channel = 1,
            .max_connection = 4,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "set_mode AP failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg), TAG, "set_config AP failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");

    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.max_uri_handlers = 8;
    http_cfg.stack_size = 8192;
    http_cfg.recv_wait_timeout = 30;
    http_cfg.send_wait_timeout = 30;

    ESP_RETURN_ON_ERROR(httpd_start(&s_httpd, &http_cfg), TAG, "httpd_start failed");

    const httpd_uri_t uris[] = {
        { .uri = "/",          .method = HTTP_GET,    .handler = handle_index },
        { .uri = "/api/files", .method = HTTP_GET,    .handler = handle_list_files },
        { .uri = "/api/files", .method = HTTP_DELETE, .handler = handle_delete_file },
        { .uri = "/upload",    .method = HTTP_POST,   .handler = handle_upload },
        { .uri = "/api/play",  .method = HTTP_POST,   .handler = handle_play },
        { .uri = "/api/ctrl",  .method = HTTP_POST,   .handler = handle_ctrl },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_httpd, &uris[i]);
    }

    s_running = true;
    ESP_LOGI(TAG, "Wi-Fi Upload AP active: SSID='%s' PASS='%s' -> %s (dir=%s)",
             WIFI_UPLOAD_AP_SSID, WIFI_UPLOAD_AP_PASS, WIFI_UPLOAD_URL, s_music_dir);
    return ESP_OK;
}

esp_err_t wifi_upload_stop(void)
{
    if (!s_running) {
        return ESP_OK;
    }
    if (s_httpd != NULL) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    esp_wifi_stop();
    s_running = false;
    ESP_LOGI(TAG, "Wi-Fi Upload AP stopped");
    return ESP_OK;
}

bool wifi_upload_is_running(void)
{
    return s_running;
}
