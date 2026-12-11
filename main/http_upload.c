#include "http_upload.h"

#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include <stdlib.h>

#include "board.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "log_buf.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gcode_stream.h"
#include "sdcard.h"

static const char *TAG = "http";
static httpd_handle_t s_srv;

static const char PAGE_HEAD[] =
    "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width'>"
    "<title>Laser - panel</title>"
    "<body style='font-family:sans-serif;max-width:480px;margin:2em auto;padding:0 1em'>"
    "<h2>Wgraj plik G-code na kartę SD</h2>"
    "<input type=file id=f accept='.nc,.gcode,.gc,.ngc,.tap,.txt'> <button onclick=up()>Wyślij</button>"
    "<p id=s></p>"
    "<h2>Aktualizacja firmware panelu</h2><p>";
static const char PAGE_TAIL[] =
    "</p><input type=file id=o accept='.bin'> <button onclick=ota()>Wgraj</button>"
    "<p id=os></p>"
    "<script>async function up(){const f=document.getElementById('f').files[0];"
    "if(!f)return;const s=document.getElementById('s');s.textContent='Wysyłanie...';"
    "const r=await fetch('/upload/'+encodeURIComponent(f.name),{method:'PUT',body:f});"
    "s.textContent=r.ok?'Zapisano: '+f.name:'Błąd '+r.status+': '+await r.text();}"
    "async function ota(){const f=document.getElementById('o').files[0];"
    "if(!f)return;const s=document.getElementById('os');s.textContent='Wgrywanie...';"
    "try{const r=await fetch('/ota',{method:'POST',body:f});"
    "s.textContent=r.ok?'Wgrano - panel uruchamia się ponownie':'Błąd '+r.status+': '+await r.text();}"
    "catch(e){s.textContent='Błąd połączenia: '+e;}}</script>";

static esp_err_t get_root(httpd_req_t *req)
{
    const esp_app_desc_t *d = esp_app_get_description();
    const esp_partition_t *p = esp_ota_get_running_partition();
    // data w opisie aplikacji nie zmienia się przy budowaniu przyrostowym - skrót ELF jest jednoznaczny
    char sha[9], ver[160];
    esp_app_get_elf_sha256(sha, sizeof sha);
    snprintf(ver, sizeof ver, "Działa: %s, obraz %s, partycja %s", d->project_name, sha, p ? p->label : "?");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req, PAGE_HEAD);
    httpd_resp_sendstr_chunk(req, ver);
    httpd_resp_sendstr_chunk(req, PAGE_TAIL);
    return httpd_resp_sendstr_chunk(req, NULL);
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
    if (httpd_start(&s_srv, &cfg) != ESP_OK) { s_srv = NULL; return; }
    httpd_uri_t root = {.uri = "/", .method = HTTP_GET, .handler = get_root};
    httpd_uri_t up = {.uri = "/upload/*", .method = HTTP_PUT, .handler = put_upload};
    httpd_uri_t ota = {.uri = "/ota", .method = HTTP_POST, .handler = post_ota};
    httpd_uri_t log = {.uri = "/log", .method = HTTP_GET, .handler = get_log};
    httpd_register_uri_handler(s_srv, &log);
    httpd_register_uri_handler(s_srv, &root);
    httpd_register_uri_handler(s_srv, &up);
    httpd_register_uri_handler(s_srv, &ota);
}

void http_upload_stop(void)
{
    if (s_srv) { httpd_stop(s_srv); s_srv = NULL; }
}
