#include "http_upload.h"

#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include <stdlib.h>

#include "board.h"
#include "board_update.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "log_buf.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gcode_stream.h"
#include "grbl_link.h"
#include "sdcard.h"

static const char *TAG = "http";
static httpd_handle_t s_srv;

// Strona (main/web/index.html) i czcionka ekranu panelu, osadzone w firmware.
extern const char index_html[] asm("_binary_index_html_start");
extern const uint8_t ttf_start[] asm("_binary_Montserrat_Medium_ttf_start");
extern const uint8_t ttf_end[] asm("_binary_Montserrat_Medium_ttf_end");

static esp_err_t get_root(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t get_font(httpd_req_t *req)
{
    httpd_resp_set_type(req, "font/ttf");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=604800");
    return httpd_resp_send(req, (const char *)ttf_start, ttf_end - ttf_start);
}

// Napis do JSON: cudzysłów i ukośnik poprzedzone '\', znaki sterujące zamienione na '?'.
static void json_str(char *out, size_t n, const char *in)
{
    size_t o = 0;
    for (; *in && o + 3 < n; in++) {
        if (*in == '"' || *in == '\\') out[o++] = '\\';
        out[o++] = (unsigned char)*in < 0x20 ? '?' : *in;
    }
    out[o] = 0;
}

// Stan dla strony: wersja panelu, karta SD, stan maszyny (jak pigułka na ekranie) i postęp zadania.
static esp_err_t get_status(httpd_req_t *req)
{
    const esp_app_desc_t *d = esp_app_get_description();
    const esp_partition_t *p = esp_ota_get_running_partition();
    // data w opisie aplikacji nie zmienia się przy budowaniu przyrostowym - skrót ELF jest jednoznaczny
    char sha[9];
    esp_app_get_elf_sha256(sha, sizeof sha);
    grbl_status_t st;
    grbl_link_get_status(&st);
    gs_status_t gs;
    gcode_stream_get(&gs);
    // bufory statyczne: serwer obsługuje żądania w jednym zadaniu, a jego stos jest mały
    static char state[2 * sizeof st.state], name[2 * SD_PATH_MAX], err[2 * sizeof gs.error_line + 80], raw[sizeof gs.error_line + 32];
    static char buf[1100];
    json_str(state, sizeof state, st.state);
    json_str(name, sizeof name, gs.name);
    raw[0] = 0;
    if (gs.state == GS_ERROR) {
        if (gs.error) snprintf(raw, sizeof raw, "error:%d w linii: %s", gs.error, gs.error_line);
        else snprintf(raw, sizeof raw, "%s", gs.message);
    }
    json_str(err, sizeof err, raw);
    // "busy": trwa praca (z karty albo z komputera) - strona chowa wtedy przesyłanie plików i aktualizacje
    bool busy = gcode_stream_active() ||
                (!st.stale && (st.state_id == GRBL_ST_RUN || st.state_id == GRBL_ST_HOLD || st.state_id == GRBL_ST_DOOR));
    int permille = gs.bytes_total ? (int)((uint64_t)gs.bytes_done * 1000 / gs.bytes_total) : 0;
    if (gs.state == GS_DONE) permille = 1000;
    snprintf(buf, sizeof buf,
             "{\"ver\":\"%s %s · %s (%s)\",\"sd\":%s,\"job\":%s,\"busy\":%s,\"stale\":%s,\"state\":\"%s\",\"mpg\":%d,"
             "\"x\":%.3f,\"y\":%.3f,\"feed\":%d,\"s\":%d,\"ovf\":%d,\"ovs\":%d,"
             "\"gs\":%d,\"name\":\"%s\",\"pm\":%d,\"elapsed\":%u,\"eta\":%d,\"lines\":%u,\"err\":\"%s\"}",
             d->project_name, d->version, sha, p ? p->label : "?", sdcard_mounted() ? "true" : "false",
             gcode_stream_active() ? "true" : "false", busy ? "true" : "false", st.stale ? "true" : "false", state, st.mpg,
             (double)st.wx, (double)st.wy, (int)st.feed, (int)st.spindle, st.ov_feed, st.ov_spindle,
             (int)gs.state, name, permille, (unsigned)gs.elapsed_s, (int)gs.eta_s, (unsigned)gs.lines_acked, err);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t get_log(httpd_req_t *req)
{
    size_t max = log_buf_size();
    char *buf = heap_caps_malloc(max, MALLOC_CAP_SPIRAM);
    if (!buf) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Brak pamięci");
    size_t n = log_buf_copy(buf, max);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    esp_err_t e = httpd_resp_send(req, buf, (ssize_t)n);
    free(buf);
    return e;
}

// ---------------------------------------------------------------- OTA

static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));          // odpowiedź HTTP musi zdążyć wyjść
    esp_restart();
}

static esp_err_t ota_fail(httpd_req_t *req, esp_ota_handle_t h, const char *status, const char *msg)
{
    if (h) esp_ota_abort(h);
    board_backlight(true);
    ESP_LOGW(TAG, "OTA: %s", msg);
    httpd_resp_set_status(req, status);
    return httpd_resp_send(req, msg, HTTPD_RESP_USE_STRLEN);
}

// POST /ota, ciało = guition_panel.bin. Obraz trafia do drugiej partycji; po restarcie bootloader
// uruchamia go w trybie próbnym – jeśli nie potwierdzi się (main.c), wraca poprzedni.
static esp_err_t post_ota(httpd_req_t *req)
{
    if (gcode_stream_active()) return ota_fail(req, 0, "409 Conflict", "Zadanie w toku");
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) return ota_fail(req, 0, "500 Internal Server Error", "Brak partycji OTA (wgraj raz przez USB)");
    if (req->content_len <= 0 || req->content_len > part->size)
        return ota_fail(req, 0, "400 Bad Request", "Nieprawidłowy rozmiar pliku");

    // Przy kasowaniu/zapisie flasha cache jest wyłączany, przerwanie DSI czeka i obraz miga zastanym
    // obrazem i kolorem cyan (CONFIG_LCD_DSI_ISR_CACHE_SAFE nie działa z esp_lvgl_port) - gasimy ekran.
    board_backlight(false);
    esp_ota_handle_t h = 0;
    if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK)
        return ota_fail(req, 0, "500 Internal Server Error", "esp_ota_begin nie powiódł się");

    // nagłówek obrazu + opis aplikacji - do sprawdzenia, czy to firmware tego panelu
    enum { HDR = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t) };
    static uint8_t hdr[HDR];
    static char buf[4096];
    int got = 0, left = req->content_len, timeouts = 0;
    bool checked = false;
    ESP_LOGI(TAG, "OTA: %d B -> %s", left, part->label);
    while (left > 0) {
        int n = httpd_req_recv(req, buf, left < (int)sizeof buf ? left : (int)sizeof buf);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 5) continue;
        if (n <= 0) return ota_fail(req, h, "500 Internal Server Error", "Przerwane przesyłanie");
        timeouts = 0;
        if (got < HDR) memcpy(hdr + got, buf, (size_t)(n < HDR - got ? n : HDR - got));
        got += n;
        left -= n;
        if (!checked && got >= HDR) {
            checked = true;
            const esp_app_desc_t *nd = (const esp_app_desc_t *)(hdr + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
            if (nd->magic_word != ESP_APP_DESC_MAGIC_WORD ||
                strncmp(nd->project_name, esp_app_get_description()->project_name, sizeof nd->project_name))
                return ota_fail(req, h, "400 Bad Request", "To nie jest firmware panelu (guition_panel.bin)");
        }
        if (esp_ota_write(h, buf, n) != ESP_OK) return ota_fail(req, h, "400 Bad Request", "Nieprawidłowy obraz");
    }
    esp_err_t e = esp_ota_end(h);           // sprawdza sumę kontrolną i chip docelowy
    if (e != ESP_OK) return ota_fail(req, 0, "400 Bad Request", "Obraz uszkodzony lub dla innego układu");
    if (esp_ota_set_boot_partition(part) != ESP_OK)
        return ota_fail(req, 0, "500 Internal Server Error", "Nie można ustawić partycji startowej");

    ESP_LOGI(TAG, "OTA: zapisano %d B, restart", got);
    httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
    xTaskCreate(restart_task, "ota_rst", 2048, NULL, 5, NULL);
    return ESP_OK;
}

// ---------------------------------------------------------------- firmware płyty

// POST /board, ciało = firmware grblHAL (.bin). Plik trafia do PSRAM, dalej zadanie bu (YMODEM + $REBOOT).
static esp_err_t post_board(httpd_req_t *req)
{
    if (bu_busy()) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_send(req, "Aktualizacja płyty już trwa", HTTPD_RESP_USE_STRLEN);
    }
    if (req->content_len <= 0 || req->content_len > BU_MAX_SIZE)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Nieprawidłowy rozmiar pliku");
    uint8_t *img = heap_caps_malloc(req->content_len, MALLOC_CAP_SPIRAM);
    if (!img) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Brak pamięci");
    int got = 0, timeouts = 0;
    while (got < (int)req->content_len) {
        int n = httpd_req_recv(req, (char *)img + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 5) continue;
        if (n <= 0) { free(img); return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Przerwane przesyłanie"); }
        timeouts = 0;
        got += n;
    }
    const char *why;
    if (!bu_start(img, got, &why)) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_send(req, why, HTTPD_RESP_USE_STRLEN);
    }
    ESP_LOGI(TAG, "firmware płyty: %d B, start aktualizacji", got);
    return httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t get_board_status(httpd_req_t *req)
{
    bu_status_t st;
    bu_get(&st);
    char buf[400];
    // msg bez cudzysłowów i ukośników wstecznych (komunikaty własne + nazwy plików z bezpiecznych znaków)
    for (char *p = st.msg; *p; p++) if (*p == '"' || *p == '\\') *p = '\'';
    snprintf(buf, sizeof buf, "{\"state\":%d,\"sent\":%d,\"total\":%d,\"msg\":\"%s\",\"old\":\"%s\",\"new\":\"%s\",\"cur\":\"%s\"}",
             st.state, st.sent, st.total, st.msg, st.build_old, st.build_new, st.build_cur);
    bu_refresh_build();      // przy następnym odczycie strony BUILD działającej płyty będzie już znany
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

// Dozwolone znaki nazwy: litery, cyfry, . _ - (bez ścieżek); rozszerzenie jak w liście plików.
static bool safe_name(const char *n)
{
    size_t l = strlen(n);
    if (l == 0 || l >= SD_NAME_MAX || n[0] == '.') return false;
    for (; *n; n++) {
        char c = *n;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static esp_err_t put_upload(httpd_req_t *req)
{
    const char *name = req->uri + strlen("/upload/");
    char clean[SD_NAME_MAX];
    // nazwa może być zakodowana procentowo - przyjmujemy tylko bezpieczne znaki, resztę odrzucamy
    strncpy(clean, name, sizeof clean - 1);
    clean[sizeof clean - 1] = 0;
    char *q = strchr(clean, '?');
    if (q) *q = 0;

    if (!safe_name(clean)) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Niedozwolona nazwa (litery, cyfry, . _ -)");
    if (gcode_stream_active()) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_send(req, "Zadanie w toku", HTTPD_RESP_USE_STRLEN);
    }
    if (!sdcard_hold()) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Brak karty SD");

    char path[SD_NAME_MAX + 16];
    snprintf(path, sizeof path, SD_MOUNT_POINT "/%s", clean);
    FILE *f = fopen(path, "w");
    if (!f) { sdcard_release(); return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Nie można utworzyć pliku"); }

    static char buf[2048];
    int left = req->content_len;
    bool ok = true;
    while (left > 0) {
        int n = httpd_req_recv(req, buf, left < (int)sizeof buf ? left : (int)sizeof buf);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0 || fwrite(buf, 1, n, f) != (size_t)n) { ok = false; break; }
        left -= n;
    }
    fclose(f);
    if (!ok) remove(path);
    sdcard_release();
    if (!ok) { return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Błąd zapisu"); }
    ESP_LOGI(TAG, "zapisano %s (%d B)", clean, (int)req->content_len);
    return httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
}

void http_upload_start(void)
{
    if (s_srv) return;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.max_uri_handlers = 12;
    if (httpd_start(&s_srv, &cfg) != ESP_OK) { s_srv = NULL; return; }
    httpd_uri_t root = {.uri = "/", .method = HTTP_GET, .handler = get_root};
    httpd_uri_t up = {.uri = "/upload/*", .method = HTTP_PUT, .handler = put_upload};
    httpd_uri_t ota = {.uri = "/ota", .method = HTTP_POST, .handler = post_ota};
    httpd_uri_t log = {.uri = "/log", .method = HTTP_GET, .handler = get_log};
    httpd_register_uri_handler(s_srv, &log);
    httpd_register_uri_handler(s_srv, &root);
    httpd_register_uri_handler(s_srv, &up);
    httpd_register_uri_handler(s_srv, &ota);
    httpd_uri_t brd = {.uri = "/board", .method = HTTP_POST, .handler = post_board};
    httpd_uri_t brs = {.uri = "/board/status", .method = HTTP_GET, .handler = get_board_status};
    httpd_register_uri_handler(s_srv, &brd);
    httpd_register_uri_handler(s_srv, &brs);
    httpd_uri_t font = {.uri = "/font.ttf", .method = HTTP_GET, .handler = get_font};
    httpd_uri_t stat = {.uri = "/status", .method = HTTP_GET, .handler = get_status};
    httpd_register_uri_handler(s_srv, &font);
    httpd_register_uri_handler(s_srv, &stat);
}

void http_upload_stop(void)
{
    if (s_srv) { httpd_stop(s_srv); s_srv = NULL; }
}
