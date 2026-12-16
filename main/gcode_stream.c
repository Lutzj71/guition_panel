#include "gcode_stream.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "gcode_scan.h"
#include "grbl_link.h"
#include "nvs.h"
#include "sdcard.h"

#define RX_WINDOW  120      // bajtów w locie (bufor RX grblHAL jest większy; zapas na znaki czasu rzeczywistego)
#define QCAP       40       // maks. linii w locie
#define GS_LINE_MAX   110      // maks. długość linii po oczyszczeniu (bez '\n')

static gs_status_t g;
static SemaphoreHandle_t s_mtx;
static TaskHandle_t s_task;
static volatile bool s_abort;
static int64_t s_run_us, s_last_us;     // czas w stanie RUNNING (bez pauz), ostatni odczyt zegara

// Dolicza czas, jaki upłynął w stanie RUNNING. Wywoływać z muteksem przed każdą zmianą g.state.
static void clock_tick(void)
{
    int64_t now = esp_timer_get_time();
    if (g.state == GS_RUNNING) s_run_us += now - s_last_us;
    s_last_us = now;
}

// kolejka linii w locie (do liczenia znaków i raportowania błędnej linii)
static char s_ql[QCAP][GS_LINE_MAX + 1];
static uint32_t s_qno[QCAP];      // numer linii w pliku (0 = linia dosłana przez panel, np. wstęp wznowienia)
static bool s_qmv[QCAP];          // linia wykonuje ruch (tworzy blok planera)
static int s_qh, s_qn, s_inflight;

// ostatnio potwierdzone ("ok") linie pliku - do wyznaczenia punktu wznowienia
#define RING 128
static struct { uint32_t line; bool moves; } s_ring[RING];
static int s_ring_n, s_ring_h;
static uint32_t s_err_line;       // linia, na którą maszyna odpowiedziała error:n
static uint32_t s_start_line = 1; // od której linii pliku zaczęto zadanie
static bool s_frozen;             // po przerwaniu zadania zapis wznowienia nie jest już aktualizowany (planer pusty po resecie)

// ---- zapis stanu wznowienia w NVS
static gs_resume_t s_rec;
static bool s_rec_loaded;

static void rec_load(void)
{
    if (s_rec_loaded) return;
    s_rec_loaded = true;
    nvs_handle_t h;
    if (nvs_open("gp_job", NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof s_rec;
    if (nvs_get_blob(h, "rec", &s_rec, &n) != ESP_OK || n != sizeof s_rec) memset(&s_rec, 0, sizeof s_rec);
    nvs_close(h);
}

static void rec_store(const gs_resume_t *r)
{
    s_rec = *r;
    nvs_handle_t h;
    if (nvs_open("gp_job", NVS_READWRITE, &h) != ESP_OK) return;
    if (r->valid) nvs_set_blob(h, "rec", r, sizeof *r);
    else nvs_erase_key(h, "rec");
    nvs_commit(h);
    nvs_close(h);
}

// Linia, od której trzeba wznowić (z muteksem). Bloki planera nie wykonane = `used` ostatnich linii z ruchem.
static uint32_t resume_line_locked(void)
{
    grbl_status_t gs;
    grbl_link_get_status(&gs);
    int used = gs.bf_used >= 0 ? gs.bf_used : 100;     // bez pola Bf: zakładamy pełny planer
    uint32_t line = s_start_line;
    if (s_ring_n > 0) {
        int newest = (s_ring_h + RING - 1) % RING;
        line = s_ring[newest].line + 1;                 // wszystko wykonane
        int moves = 0;
        for (int i = 0; i < s_ring_n; i++) {
            int idx = (s_ring_h + RING - 1 - i) % RING;
            if (s_ring[idx].moves && ++moves <= used) line = s_ring[idx].line;
            else if (moves > used) break;
        }
    }
    if (s_err_line && s_err_line < line) line = s_err_line;
    return line;
}

// Zapisuje punkt wznowienia (nie wołać z muteksem). Pomija zadania, które nie ruszyły z linii 1.
static void save_resume(void)
{
    if (s_frozen) return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    gs_resume_t r;
    memset(&r, 0, sizeof r);
    r.line = resume_line_locked();
    strncpy(r.name, g.name, sizeof r.name - 1);
    r.size = g.bytes_total;
    r.valid = g.name[0] && r.line > 1;
    xSemaphoreGive(s_mtx);
    if (r.valid && (!s_rec.valid || s_rec.line != r.line || strcmp(s_rec.name, r.name)))
        rec_store(&r);
}

static void ensure_init(void)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
}

static void on_resp(bool ok, int err, void *ctx)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_qn > 0) {
        if (!ok && (g.state == GS_RUNNING || g.state == GS_PAUSED)) {
            clock_tick();
            g.state = GS_ERROR;
            g.error = err;
            strncpy(g.error_line, s_ql[s_qh], sizeof g.error_line - 1);
            s_err_line = s_qno[s_qh];
        } else if (ok && s_qno[s_qh]) {
            s_ring[s_ring_h].line = s_qno[s_qh];
            s_ring[s_ring_h].moves = s_qmv[s_qh];
            s_ring_h = (s_ring_h + 1) % RING;
            if (s_ring_n < RING) s_ring_n++;
        }
        s_inflight -= (int)strlen(s_ql[s_qh]) + 1;
        s_qh = (s_qh + 1) % QCAP;
        s_qn--;
        g.lines_acked++;
    }
    xSemaphoreGive(s_mtx);
    if (s_task) xTaskNotifyGive(s_task);
}

static void finish(gs_state_t st, const char *msg)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    clock_tick();
    if (g.state != GS_ERROR && g.state != GS_ABORTED) g.state = st;
    if (msg) strncpy(g.message, msg, sizeof g.message - 1);
    bool done = g.state == GS_DONE;
    xSemaphoreGive(s_mtx);
    if (done && s_rec.valid) { gs_resume_t none = {0}; rec_store(&none); }
}

static bool s_need_reset;      // łącze padło w trakcie zadania: po powrocie trzeba wysłać reset i M5

// Przerywa zadanie z powodu zdarzenia po stronie maszyny lub łącza. Reset (po '!') gasi laser i czyści bufor planera.
static void fail(const char *msg, bool reset)
{
    save_resume();
    s_frozen = true;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    clock_tick();
    if (g.state == GS_RUNNING || g.state == GS_PAUSED) {
        g.state = GS_ERROR;
        g.error = 0;
        strncpy(g.message, msg, sizeof g.message - 1);
    }
    s_qh = s_qn = s_inflight = 0;       // po resecie odpowiedzi na linie w locie już nie przyjdą
    xSemaphoreGive(s_mtx);
    if (reset) {
        grbl_send_realtime('!');
        vTaskDelay(pdMS_TO_TICKS(80));
        grbl_send_realtime((char)0x18);
    }
}

// Zwraca powód przerwania zadania albo NULL. Wywoływane z zadania strumieniującego co ~100 ms.
static const char *safety_check(bool *reset)
{
    grbl_status_t gs;
    grbl_link_get_status(&gs);
    *reset = true;
    if (gs.stale) { s_need_reset = true; return "Utrata łączności z maszyną – zadanie przerwane"; }
    if (gs.state_id == GRBL_ST_ALARM) return "Alarm maszyny – zadanie przerwane";
    if (gs.mpg == 0) { *reset = false; return "Sterowanie przejął komputer – zadanie przerwane"; }
    return NULL;
}

static void stream_task(void *arg)
{
    char path[sizeof g.name + 16];
    snprintf(path, sizeof path, SD_MOUNT_POINT "/%s", g.name);
    if (!sdcard_hold()) { finish(GS_ERROR, "brak karty SD"); s_task = NULL; vTaskDelete(NULL); }
    FILE *f = fopen(path, "r");
    if (!f) { sdcard_release(); finish(GS_ERROR, "nie można otworzyć pliku"); s_task = NULL; vTaskDelete(NULL); }

    char raw[256], cl[GS_LINE_MAX + 1];
    bool have = false, eof = false;
    int len = 0;
    uint32_t lineno = 0, cur_no = 0;      // numer ostatnio przeczytanej linii pliku / linii oczekującej na wysłanie
    bool cur_mv = false;
    gc_state_t ss;                        // stan modalny na początku następnej linii (do oznaczania linii z ruchem)
    gc_move_t mv;
    gc_init(&ss);
    char pre[6][GS_LINE_MAX + 1];
    int npre = 0, ipre = 0;
    int64_t t_save = esp_timer_get_time();

    if (s_start_line > 1) {
        // wznowienie: odtwórz stan modalny z linii poprzedzających punkt wznowienia
        while (lineno + 1 < s_start_line && fgets(raw, sizeof raw, f)) {
            if (s_abort) break;
            if (strchr(raw, '\n') || feof(f)) lineno++;
            if (raw[0] == '%') continue;
            if (gc_clean_line(raw, cl, GS_LINE_MAX) > 0) gc_apply(&ss, cl, &mv);
        }
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        g.bytes_done = (uint32_t)ftell(f);
        xSemaphoreGive(s_mtx);
        snprintf(pre[npre++], sizeof pre[0], "G90 G21");
        snprintf(pre[npre++], sizeof pre[0], "G0 X%.3f Y%.3f", (double)ss.x, (double)ss.y);
        if (ss.spindle) snprintf(pre[npre++], sizeof pre[0], "M%d S%g", ss.spindle, (double)ss.s);
        if (ss.motion >= 1) snprintf(pre[npre++], sizeof pre[0], "G1 X%.3f Y%.3f F%g", (double)ss.x, (double)ss.y,
                                     (double)(ss.feed > 0 ? ss.feed : 1000));
        if (!ss.metric) snprintf(pre[npre++], sizeof pre[0], "G20");
        if (!ss.absolute) snprintf(pre[npre++], sizeof pre[0], "G91");
    }

    for (;;) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        gs_state_t st = g.state;
        xSemaphoreGive(s_mtx);

        if (s_abort || st == GS_ABORTED) break;
        if (st == GS_RUNNING || st == GS_PAUSED) {
            bool reset;
            const char *why = safety_check(&reset);
            if (why) { fail(why, reset); continue; }
        }
        if (st == GS_ERROR) {
            if (s_need_reset) {          // łącze wróciło: maszyna mogła dalej palić z bufora - reset i M5
                grbl_status_t gs;
                grbl_link_get_status(&gs);
                if (!gs.stale) {
                    s_need_reset = false;
                    grbl_send_realtime('!');
                    vTaskDelay(pdMS_TO_TICKS(80));
                    grbl_send_realtime((char)0x18);
                    vTaskDelay(pdMS_TO_TICKS(500));
                    grbl_send_line("M5");
                }
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
            continue;
        }
        if (st == GS_PAUSED) { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50)); continue; }

        if (st == GS_RUNNING && esp_timer_get_time() - t_save > 15000000LL) { t_save = esp_timer_get_time(); save_resume(); }

        if (!have && !eof && ipre < npre) {
            strcpy(cl, pre[ipre++]);
            len = (int)strlen(cl);
            cur_no = 0;
            cur_mv = false;
            have = true;
        }
        if (!have && !eof) {
            if (!fgets(raw, sizeof raw, f)) {
                // błąd odczytu (np. wyjęta karta) to nie koniec pliku - nie wolno zgłosić "ukończono"
                if (ferror(f)) { finish(GS_ERROR, "błąd odczytu karty SD"); continue; }
                eof = true;
            }
            else {
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                g.bytes_done = (uint32_t)ftell(f);
                xSemaphoreGive(s_mtx);
                if (strchr(raw, '\n') || feof(f)) lineno++;
                if (raw[0] == '%') continue;
                len = gc_clean_line(raw, cl, GS_LINE_MAX);
                if (len < 0) { finish(GS_ERROR, "linia dłuższa niż 110 znaków"); continue; }
                if (len == 0) continue;
                gc_apply(&ss, cl, &mv);
                cur_no = lineno;
                cur_mv = mv.is_move;
                have = true;
            }
        }

        if (eof) {
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            int pending = s_qn;
            xSemaphoreGive(s_mtx);
            grbl_status_t gs;
            grbl_link_get_status(&gs);
            if (pending == 0 && gs.state_id == GRBL_ST_IDLE && !gs.stale) { finish(GS_DONE, NULL); break; }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
            continue;
        }

        xSemaphoreTake(s_mtx, portMAX_DELAY);
        bool room = (s_inflight + len + 1 <= RX_WINDOW) && (s_qn < QCAP);
        if (room) {
            int qi = (s_qh + s_qn) % QCAP;
            strcpy(s_ql[qi], cl);
            s_qno[qi] = cur_no;
            s_qmv[qi] = cur_mv;
            s_qn++;
            s_inflight += len + 1;
            g.lines_sent++;
        }
        xSemaphoreGive(s_mtx);
        if (room) { grbl_send_line(cl); have = false; }
        else ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    }

    fclose(f);
    sdcard_release();
    s_task = NULL;
    vTaskDelete(NULL);
}

static bool start_job(const char *name, uint32_t from_line, const char **why)
{
    ensure_init();
    static bool reg;
    if (!reg) { reg = true; grbl_link_add_response_cb(on_resp, NULL); }

    const char *dummy;
    if (!why) why = &dummy;
    grbl_status_t st;
    grbl_link_get_status(&st);

    if (!sdcard_mounted())              { *why = "Brak karty SD"; return false; }
    if (gcode_stream_active() || s_task) { *why = "Zadanie już trwa"; return false; }
    if (st.stale)                       { *why = "Brak łącza z maszyną"; return false; }
    if (st.mpg == 0)                    { *why = "Sterowanie ma komputer (MPG wyłączone)"; return false; }
    if (st.state_id != GRBL_ST_IDLE)    { *why = "Maszyna nie jest w stanie Idle"; return false; }

    char path[sizeof g.name + 16];
    struct stat sb;
    snprintf(path, sizeof path, SD_MOUNT_POINT "/%.*s", SD_PATH_MAX - 1, name);
    if (stat(path, &sb) != 0)           { *why = "Nie znaleziono pliku"; return false; }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    memset(&g, 0, sizeof g);
    strncpy(g.name, name, sizeof g.name - 1);
    g.bytes_total = (uint32_t)sb.st_size;
    g.state = GS_RUNNING;
    g.eta_s = -1;
    s_run_us = 0;
    s_last_us = esp_timer_get_time();
    s_qh = s_qn = s_inflight = 0;
    s_ring_n = s_ring_h = 0;
    s_err_line = 0;
    s_frozen = false;
    s_start_line = from_line ? from_line : 1;
    s_abort = false;
    s_need_reset = false;
    xSemaphoreGive(s_mtx);
    rec_load();
    if (from_line <= 1 && s_rec.valid) { gs_resume_t none = {0}; rec_store(&none); }     // nowe zadanie zastępuje stary zapis

    if (xTaskCreate(stream_task, "gcode", 6144, NULL, 5, &s_task) != pdPASS) {
        g.state = GS_IDLE;
        *why = "Brak pamięci na zadanie";
        return false;
    }
    return true;
}

bool gcode_stream_start(const char *name, const char **why)
{
    return start_job(name, 1, why);
}

bool gcode_stream_resume_info(gs_resume_t *out)
{
    ensure_init();
    rec_load();
    *out = s_rec;
    return s_rec.valid;
}

void gcode_stream_resume_forget(void)
{
    ensure_init();
    rec_load();
    if (s_rec.valid) { gs_resume_t none = {0}; rec_store(&none); }
}

bool gcode_stream_resume_job(const char **why)
{
    const char *dummy;
    if (!why) why = &dummy;
    gs_resume_t r;
    if (!gcode_stream_resume_info(&r)) { *why = "Brak zapisanego zadania"; return false; }
    char path[SD_PATH_MAX + 16];
    struct stat sb;
    snprintf(path, sizeof path, SD_MOUNT_POINT "/%.*s", SD_PATH_MAX - 1, r.name);
    if (stat(path, &sb) != 0) { *why = "Nie znaleziono pliku zadania"; return false; }
    if ((uint32_t)sb.st_size != r.size) { *why = "Plik zmienił się od przerwania"; return false; }
    return start_job(r.name, r.line, why);
}

void gcode_stream_pause(void)
{
    ensure_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool run = g.state == GS_RUNNING;
    clock_tick();
    if (run) g.state = GS_PAUSED;
    xSemaphoreGive(s_mtx);
    if (run) { grbl_send_realtime('!'); save_resume(); }
}

void gcode_stream_resume(void)
{
    ensure_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool paused = g.state == GS_PAUSED;
    clock_tick();
    if (paused) g.state = GS_RUNNING;
    xSemaphoreGive(s_mtx);
    if (paused) { grbl_send_realtime('~'); if (s_task) xTaskNotifyGive(s_task); }
}

void gcode_stream_stop(void)
{
    ensure_init();
    rec_load();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool had_job = g.state == GS_RUNNING || g.state == GS_PAUSED || g.state == GS_ERROR;
    xSemaphoreGive(s_mtx);
    if (had_job) { save_resume(); s_frozen = true; }    // przed resetem: planer jeszcze pokazuje, ile bloków nie wykonano
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool act = g.state == GS_RUNNING || g.state == GS_PAUSED || g.state == GS_ERROR;
    clock_tick();
    if (act) g.state = GS_ABORTED;
    s_abort = true;
    xSemaphoreGive(s_mtx);
    if (s_task) xTaskNotifyGive(s_task);
    // zatrzymanie ruchu, potem miękki reset - wyłącza laser i czyści bufor planera
    grbl_send_realtime('!');
    vTaskDelay(pdMS_TO_TICKS(80));
    grbl_send_realtime(0x18);
}

void gcode_stream_get(gs_status_t *out)
{
    ensure_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    clock_tick();
    *out = g;
    xSemaphoreGive(s_mtx);
    out->elapsed_s = (uint32_t)(s_run_us / 1000000);
    out->eta_s = -1;
    if (out->state == GS_RUNNING || out->state == GS_PAUSED) {
        float frac = out->bytes_total ? (float)out->bytes_done / out->bytes_total : 0;
        if (frac >= 0.02f && out->elapsed_s >= 10) {
            out->eta_s = (int32_t)(out->elapsed_s * (1.0f - frac) / frac);       // z dotychczasowego tempa
        } else {
            preview_t pv;                                                          // szacunek z analizy pliku
            preview_get(&pv);
            if (pv.state == PV_DONE && !strcmp(pv.name, out->name) && pv.time_s > 0)
                out->eta_s = (int32_t)(pv.time_s * (1.0f - frac));
        }
    } else if (out->state == GS_DONE) out->eta_s = 0;
}

bool gcode_stream_active(void)
{
    ensure_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool a = g.state == GS_RUNNING || g.state == GS_PAUSED || g.state == GS_ERROR;
    xSemaphoreGive(s_mtx);
    return a;
}

void gcode_stream_dismiss(void)
{
    ensure_init();
    if (g.state == GS_ERROR) gcode_stream_stop();       // zadanie po błędzie: zatrzymaj (reset gasi laser) i zamknij
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (g.state == GS_DONE || g.state == GS_ABORTED) g.state = GS_IDLE;
    xSemaphoreGive(s_mtx);
}
