#include "board_update.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gcode_stream.h"
#include "grbl_link.h"
#include "nvs.h"
#include "settings_backup.h"

static const char *TAG = "bu";

#define SOH 0x01
#define STX 0x02
#define EOT 0x04
#define ACK 0x06
#define NAK 0x15
#define CAN 0x18

#define RETRIES     10
#define ACK_MS      3000        // płyta odpowiada NAK po 1 s ciszy, więc 3 s bez niczego = coś nie tak
#define BOOT_MS     40000       // bootloader wgrywa 211 KB w ok. 12,6 s
#define MAX_OLD     8
#define NAME_LEN    64

static SemaphoreHandle_t s_mtx;
static bu_status_t s_st;
static TaskHandle_t s_task;
static uint8_t *s_img;
static size_t s_size;

// przechwytywanie linii z łącza (tryb tekstowy)
static volatile bool s_wait;
static volatile int s_cap;          // 1 = BUILD z $I, 2 = pliki .bin z $F+, 3 = baner startowy
static volatile int64_t s_last_line_us;
static char s_build[24];
static char s_old[MAX_OLD][NAME_LEN];
static volatile int s_old_n;
static volatile bool s_banner;
static char s_cur[24];              // BUILD działającej płyty (odczyt poza aktualizacją)
static int64_t s_cur_try_us;

static void set_msg(bu_state_t st, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_msg(bu_state_t st, const char *fmt, ...)
{
    char m[sizeof s_st.msg];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof m, fmt, ap);
    va_end(ap);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_st.state = st;
    strlcpy(s_st.msg, m, sizeof s_st.msg);
    xSemaphoreGive(s_mtx);
    if (st == BU_ERROR) ESP_LOGW(TAG, "%s", m);
    else                ESP_LOGI(TAG, "%s", m);
}

static void set_sent(int n)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_st.sent = n;
    xSemaphoreGive(s_mtx);
}

static void on_line(const char *line, void *ctx)
{
    if (!s_task) return;
    s_last_line_us = esp_timer_get_time();
    if (!strncmp(line, "GrblHAL", 7)) s_banner = true;
    if (s_cap == 1) {
        // [DRIVER OPTIONS:BUILD=2026-12-11 14:22:33] (może być więcej opcji po przecinku)
        const char *b = strstr(line, "BUILD=");
        if (line[0] == '[' && b) {
            b += 6;
            size_t n = strcspn(b, ",]");
            if (n >= sizeof s_build) n = sizeof s_build - 1;
            memcpy(s_build, b, n);
            s_build[n] = 0;
        }
    } else if (s_cap == 2) {
        // [FILE:/fw1211.bin|SIZE:211000] - tylko katalog główny
        if (strncmp(line, "[FILE:/", 7)) return;
        const char *nm = line + 7;
        size_t n = strcspn(nm, "|]");
        if (n < 5 || n >= NAME_LEN || memchr(nm, '/', n)) return;
        if (strncasecmp(nm + n - 4, ".bin", 4)) return;
        if (s_old_n < MAX_OLD) {
            memcpy(s_old[s_old_n], nm, n);
            s_old[s_old_n][n] = 0;
            s_old_n++;
        }
    }
}

static void on_resp(bool ok, int err, void *ctx)
{
    if (!s_wait || !s_task) return;
    s_wait = false;
    xTaskNotify(s_task, ok ? 1u : (0x10000u | (uint32_t)err), eSetValueWithOverwrite);
}

// Linia + czekanie na ok/error. Limit liczony od ostatniej odebranej linii ($F+ na dużej karcie trwa długo).
// 1 = ok, 0 = error (*err), -1 = brak odpowiedzi.
static int send_wait(const char *cmd, int idle_ms, int *err)
{
    uint32_t v;
    xTaskNotifyWait(0, UINT32_MAX, &v, 0);
    s_last_line_us = esp_timer_get_time();
    s_wait = true;
    if (!grbl_send_line(cmd)) { s_wait = false; return -1; }
    for (;;) {
        if (xTaskNotifyWait(0, UINT32_MAX, &v, pdMS_TO_TICKS(500)) == pdTRUE) break;
        if (esp_timer_get_time() - s_last_line_us > idle_ms * 1000LL) { s_wait = false; return -1; }
    }
    if (v == 1) return 1;
    if (err) *err = (int)(v & 0xFFFF);
    return 0;
}

static bool read_build(char *out, size_t n)
{
    s_build[0] = 0;
    s_cap = 1;
    int r = send_wait("$I", 3000, NULL);
    s_cap = 0;
    strlcpy(out, s_build, n);
    return r == 1 && s_build[0];
}

static bool wait_status(bool (*cond)(const grbl_status_t *), int ms)
{
    for (int t = 0; t < ms; t += 100) {
        grbl_status_t st;
        grbl_link_get_status(&st);
        if (!st.stale && cond(&st)) return true;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return false;
}
static bool mpg_known(const grbl_status_t *st) { return st->mpg >= 0; }
static bool mpg_panel(const grbl_status_t *st) { return st->mpg == 1; }

// ---------------------------------------------------------------- YMODEM

static uint16_t crc16(const uint8_t *p, size_t n)
{
    uint16_t c = 0;
    while (n--) {
        c ^= (uint16_t)(*p++) << 8;
        for (int i = 0; i < 8; i++) c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
    }
    return c;
}

// Czeka na ACK/NAK/CAN, pozostałe bajty (np. [MSG:...]) pomija. Zwraca ACK, NAK, CAN albo -1.
static int wait_ack(int ms)
{
    int64_t end = esp_timer_get_time() + ms * 1000LL;
    int cans = 0;
    for (;;) {
        int left = (int)((end - esp_timer_get_time()) / 1000);
        if (left <= 0) return -1;
        uint8_t b;
        int c = grbl_raw_read(&b, left);
        if (c < 0) return -1;
        if (c == ACK || c == NAK) return c;
        if (c == CAN) { if (++cans >= 2) return CAN; } else cans = 0;
    }
}

static void wait_c(int ms)
{
    int64_t end = esp_timer_get_time() + ms * 1000LL;
    uint8_t b;
    int left;
    while ((left = (int)((end - esp_timer_get_time()) / 1000)) > 0)
        if (grbl_raw_read(&b, left) == 'C') return;
}

// Wysyła pakiet (cały naraz - płyta po 1 s ciszy zaczyna pakiet od nowa) i czeka na ACK.
// 1 = ACK, 0 = płyta przerwała (CAN CAN), -1 = brak potwierdzenia po RETRIES próbach.
static int send_packet(uint8_t seq, const uint8_t *data, size_t len)
{
    static uint8_t pkt[3 + 1024 + 2];
    pkt[0] = len == 1024 ? STX : SOH;
    pkt[1] = seq;
    pkt[2] = (uint8_t)~seq;
    memcpy(pkt + 3, data, len);
    uint16_t c = crc16(data, len);
    pkt[3 + len] = (uint8_t)(c >> 8);
    pkt[4 + len] = (uint8_t)c;
    for (int i = 0; i < RETRIES; i++) {
        grbl_raw_flush();
        grbl_raw_write(pkt, len + 5);
        int r = wait_ack(ACK_MS);
        if (r == ACK) return 1;
        if (r == CAN) return 0;
        ESP_LOGW(TAG, "pakiet %u: %s, ponawiam", seq, r == NAK ? "NAK" : "brak odpowiedzi");
        if (r < 0) vTaskDelay(pdMS_TO_TICKS(1200));    // niech płyta odczeka swoją sekundę ciszy
    }
    return -1;
}

// 1 = przesłano, 0/-1 = błąd (komunikat ustawiony)
static int ymodem_send(const char *name, const uint8_t *img, size_t size)
{
    uint8_t blk[1024];
    memset(blk, 0, 128);
    int l = snprintf((char *)blk, 128, "%s", name);
    snprintf((char *)blk + l + 1, 128 - l - 1, "%u", (unsigned)size);
    int r = send_packet(0, blk, 128);
    if (r <= 0) {
        set_msg(BU_ERROR, r == 0 ? "Płyta nie może utworzyć pliku (karta SD płyty?)"
                                 : "Płyta nie odpowiada na YMODEM (czy firmware płyty ma obsługę YM?)");
        return r;
    }
    wait_c(2000);

    uint8_t seq = 1;
    for (size_t off = 0; off < size; off += 1024, seq++) {
        size_t n = size - off < 1024 ? size - off : 1024;
        memcpy(blk, img + off, n);
        if (n < 1024) memset(blk + n, 0x1A, 1024 - n);
        r = send_packet(seq, blk, 1024);
        if (r <= 0) {
            set_msg(BU_ERROR, r == 0 ? "Płyta przerwała odbiór (błąd zapisu na karcie?) przy %u KB"
                                     : "Brak potwierdzenia od płyty przy %u KB", (unsigned)(off / 1024));
            return r;
        }
        set_sent((int)(off + n));
    }

    // EOT -> ACK 'C', potem pusty pakiet 0 kończący sesję
    uint8_t e = EOT;
    for (int i = 0; i < RETRIES; i++) {
        grbl_raw_flush();
        grbl_raw_write(&e, 1);
        r = wait_ack(ACK_MS);
        if (r == ACK || r == CAN) break;
    }
    if (r != ACK) { set_msg(BU_ERROR, "Płyta nie potwierdziła końca pliku (EOT)"); return -1; }
    wait_c(2000);
    memset(blk, 0, 128);
    if (send_packet(0, blk, 128) != 1) ESP_LOGW(TAG, "brak ACK na pusty pakiet 0 (plik i tak zapisany)");
    return 1;
}

// ---------------------------------------------------------------- przebieg

static void load_last(char *out, size_t n)
{
    out[0] = 0;
    nvs_handle_t h;
    if (nvs_open("board", NVS_READONLY, &h) != ESP_OK) return;
    size_t l = n;
    if (nvs_get_str(h, "fw", out, &l) != ESP_OK) out[0] = 0;
    nvs_close(h);
}

static void save_last(const char *name)
{
    nvs_handle_t h;
    if (nvs_open("board", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "fw", name);
    nvs_commit(h);
    nvs_close(h);
}

static void delete_file(const char *name)
{
    char cmd[NAME_LEN + 8];
    snprintf(cmd, sizeof cmd, "$FD=/%s", name);
    int err = 0;
    int r = send_wait(cmd, 5000, &err);
    ESP_LOGI(TAG, "%s -> %s", cmd, r == 1 ? "ok" : r == 0 ? (err == 89 ? "brak pliku" : "błąd") : "brak odpowiedzi");
}

static void run(void)
{
    char name[16], last[NAME_LEN];
    grbl_status_t st;

    // 1. warunki: łącze, sterowanie z panelu, Idle ($FD i $F+ wymagają Idle)
    grbl_link_get_status(&st);
    if (st.stale)                  { set_msg(BU_ERROR, "Brak łącza z płytą"); return; }
    if (st.mpg != 1)               { set_msg(BU_ERROR, "Przełącz sterowanie na panel (MPG)"); return; }
    if (st.state_id == GRBL_ST_ALARM) {      // np. po restarcie płyty przy $22=13 (blokada do bazowania)
        set_msg(BU_ERROR, "Płyta w alarmie – wykonaj bazowanie ($H) lub odblokuj ($X); aktualizacja wymaga stanu Idle");
        return;
    }
    if (st.state_id != GRBL_ST_IDLE) { set_msg(BU_ERROR, "Płyta musi być w stanie Idle (jest %s)", st.state); return; }

    set_msg(BU_BUSY, "Odczyt wersji firmware płyty");
    if (!read_build(s_st.build_old, sizeof s_st.build_old))
        ESP_LOGW(TAG, "$I bez BUILD= - nie będzie można potwierdzić aktualizacji");

    // 2. sprzątanie: bootloader bierze tylko jeden .bin, a ten sam plik drugi raz nie jest wgrywany
    set_msg(BU_BUSY, "Szukanie starych plików .bin na karcie płyty");
    s_old_n = 0;
    s_cap = 2;
    int r = send_wait("$F+", 10000, NULL);
    s_cap = 0;
    if (r != 1) ESP_LOGW(TAG, "$F+ bez ok (%d) - usuwam tylko znane pliki", r);
    load_last(last, sizeof last);
    bool last_listed = false;
    for (int i = 0; i < s_old_n; i++) {
        if (!strcasecmp(s_old[i], last)) last_listed = true;
        set_msg(BU_BUSY, "Usuwanie %s z karty płyty", s_old[i]);
        delete_file(s_old[i]);
    }
    if (last[0] && !last_listed) delete_file(last);

    // 3. nazwa inna niż ostatnio wgrana (bootloader nie wgrywa drugi raz tej samej)
    do snprintf(name, sizeof name, "fw%06lx.bin", (unsigned long)(esp_random() & 0xFFFFFF));
    while (!strcasecmp(name, last));

    // 4. YMODEM
    set_msg(BU_BUSY, "Wysyłanie %s (%u KB)", name, (unsigned)(s_size / 1024));
    grbl_raw_begin();
    int64_t t0 = esp_timer_get_time();
    r = ymodem_send(name, s_img, s_size);
    if (r <= 0) {
        if (r < 0) { uint8_t c[2] = {CAN, CAN}; grbl_raw_write(c, 2); }
        vTaskDelay(pdMS_TO_TICKS(1500));
        grbl_raw_end();
        vTaskDelay(pdMS_TO_TICKS(1000));
        delete_file(name);       // niepełny plik bootloader wziąłby za firmware
        return;
    }
    grbl_raw_end();
    ESP_LOGI(TAG, "wysłano %u B w %lld ms", (unsigned)s_size, (esp_timer_get_time() - t0) / 1000);
    save_last(name);

    // 5. restart - bootloader wgrywa plik (ok. 12,6 s)
    set_msg(BU_BUSY, "Restart płyty, bootloader wgrywa firmware");
    s_banner = false;
    s_cap = 3;
    grbl_send_line("$REBOOT");
    int64_t tb = esp_timer_get_time();
    while (!s_banner && esp_timer_get_time() - tb < BOOT_MS * 1000LL) vTaskDelay(pdMS_TO_TICKS(100));
    s_cap = 0;
    if (!s_banner) {
        set_msg(BU_ERROR, "Płyta nie zgłosiła się po restarcie w %d s (plik %s na karcie płyty)", BOOT_MS / 1000, name);
        return;
    }
    ESP_LOGI(TAG, "płyta wystartowała po %lld ms", (esp_timer_get_time() - tb) / 1000);

    // 6. sterowanie z powrotem na panel i porównanie znacznika builda
    vTaskDelay(pdMS_TO_TICKS(500));
    if (wait_status(mpg_known, 8000)) {
        grbl_mpg_request(true);
        wait_status(mpg_panel, 3000);
    }
    bool have_new = read_build(s_st.build_new, sizeof s_st.build_new);
    if (!have_new)
        set_msg(BU_DONE, "Płyta uruchomiona ponownie; nie można potwierdzić wersji (brak BUILD= w $I)");
    else if (s_st.build_old[0] && !strcmp(s_st.build_old, s_st.build_new))
        set_msg(BU_ERROR, "Bootloader nie wgrał pliku - wersja bez zmian (%s)", s_st.build_new);
    else
        set_msg(BU_DONE, "Zaktualizowano płytę: %s", s_st.build_new);
}

static void task(void *arg)
{
    run();
    if (grbl_raw_active()) grbl_raw_end();
    free(s_img);
    s_img = NULL;
    s_task = NULL;
    vTaskDelete(NULL);
}

void bu_init(void)
{
    s_mtx = xSemaphoreCreateMutex();
    grbl_link_add_line_cb(on_line, NULL);
    grbl_link_add_response_cb(on_resp, NULL);
}

// Tablica wektorów STM32F103RE: SP w RAM (64 KB), reset w obszarze aplikacji za bootloaderem, bit Thumb.
static bool image_ok(const uint8_t *p, size_t n)
{
    if (n < 1024 || n > BU_MAX_SIZE) return false;
    uint32_t sp = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
    uint32_t pc = p[4] | p[5] << 8 | p[6] << 16 | (uint32_t)p[7] << 24;
    return sp > 0x20000000 && sp <= 0x20010000 && (pc & 1) && pc >= 0x08007000 && pc < 0x0807E000;
}

bool bu_start(uint8_t *img, size_t size, const char **why)
{
    *why = NULL;
    if (bu_busy())                *why = "Aktualizacja płyty już trwa";
    else if (gcode_stream_active()) *why = "Najpierw zakończ zadanie";
    else if (sb_busy())           *why = "Trwa operacja na ustawieniach";
    else if (s_task)              *why = "Płyta jest chwilowo odpytywana o wersję, spróbuj za chwilę";
    else if (!image_ok(img, size)) *why = "To nie jest firmware płyty (tablica wektorów STM32 od 0x08007000)";
    if (*why) { free(img); return false; }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_st = (bu_status_t){.state = BU_BUSY, .total = (int)size};
    xSemaphoreGive(s_mtx);
    s_img = img;
    s_size = size;
    if (xTaskCreate(task, "bu", 6144, NULL, 5, &s_task) != pdPASS) {
        free(img);
        s_img = NULL;
        set_msg(BU_IDLE, "-");
        *why = "Nie można uruchomić zadania";
        return false;
    }
    return true;
}

bool bu_busy(void)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool b = s_st.state == BU_BUSY;
    xSemaphoreGive(s_mtx);
    return b;
}

static void cur_task(void *arg)
{
    char b[sizeof s_cur];
    s_task = xTaskGetCurrentTaskHandle();      // odbiór linii i odpowiedzi z łącza działa tylko przy ustawionym s_task
    bool ok = read_build(b, sizeof b);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (ok) strlcpy(s_cur, b, sizeof s_cur);
    xSemaphoreGive(s_mtx);
    s_task = NULL;
    vTaskDelete(NULL);
}

void bu_refresh_build(void)
{
    if (s_task || bu_busy() || gcode_stream_active() || grbl_raw_active() || sb_busy()) return;
    int64_t now = esp_timer_get_time();
    if (s_cur_try_us && now - s_cur_try_us < 15000000LL) return;
    grbl_status_t st;
    grbl_link_get_status(&st);
    if (st.stale || st.mpg != 1 || (st.state_id != GRBL_ST_IDLE && st.state_id != GRBL_ST_ALARM)) return;
    s_cur_try_us = now;
    TaskHandle_t h = NULL;
    if (xTaskCreate(cur_task, "bu_cur", 4096, NULL, 4, &h) == pdPASS) s_task = h;
}

void bu_get(bu_status_t *out)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *out = s_st;
    strlcpy(out->build_cur, s_cur, sizeof out->build_cur);
    xSemaphoreGive(s_mtx);
}
