#include "settings_backup.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gcode_stream.h"
#include "grbl_link.h"
#include "sdcard.h"
#include "settings.h"

static const char *TAG = "sb";

#define MAXL     256        // grblHAL ma ok. 150 ustawień
#define LLEN     96
#define RESP_MS  5000       // zapis ustawienia do flasha płyty bywa wolny
#define SB_SKIP_ID 720      // szybkość portu MPG - zmiana w trakcie przywracania zerwałaby łącze z panelem

typedef struct { int n; char l[MAXL][LLEN]; } lines_t;

static SemaphoreHandle_t s_mtx;
static sb_status_t s_st;
static TaskHandle_t s_task;

// przechwytywanie odpowiedzi łącza
static lines_t *volatile s_cap;
static volatile char s_cap_kind;     // '$' dla $$, '[' dla $I
static volatile bool s_wait;

static void on_line(const char *line, void *ctx)
{
    lines_t *c = s_cap;
    if (!c || line[0] != s_cap_kind) return;
    if (c->n < MAXL) strlcpy(c->l[c->n++], line, LLEN);
}

static void on_resp(bool ok, int err, void *ctx)
{
    if (!s_wait || !s_task) return;
    s_wait = false;
    xTaskNotify(s_task, ok ? 1u : (0x10000u | (uint32_t)err), eSetValueWithOverwrite);
}

static void set_state(sb_state_t st, const char *msg)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_st.state = st;
    if (msg) strlcpy(s_st.msg, msg, sizeof s_st.msg);
    xSemaphoreGive(s_mtx);
    if (msg) ESP_LOGI(TAG, "%s", msg);
}

static void set_progress(int done, int total)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_st.done = done;
    s_st.total = total;
    xSemaphoreGive(s_mtx);
}

// Wysyła linię i czeka na ok/error. 1 = ok, 0 = error (w *err), -1 = brak odpowiedzi.
static int send_wait(const char *cmd, int *err)
{
    uint32_t v;
    xTaskNotifyWait(0, UINT32_MAX, &v, 0);     // usuń zaległe powiadomienie
    s_wait = true;
    if (!grbl_send_line(cmd)) { s_wait = false; return -1; }
    if (xTaskNotifyWait(0, UINT32_MAX, &v, pdMS_TO_TICKS(RESP_MS)) != pdTRUE) { s_wait = false; return -1; }
    if (v == 1) return 1;
    if (err) *err = (int)(v & 0xFFFF);
    return 0;
}

static bool capture(const char *cmd, char kind, lines_t *dst)
{
    dst->n = 0;
    s_cap_kind = kind;
    s_cap = dst;
    int r = send_wait(cmd, NULL);
    s_cap = NULL;
    return r == 1 && dst->n > 0;
}

// "$100=80.000" -> id 100, wartość "80.000". false, gdy linia nie jest ustawieniem.
static bool parse_setting(const char *l, unsigned *id, const char **val)
{
    if (l[0] != '$' || l[1] < '0' || l[1] > '9') return false;
    char *e;
    *id = (unsigned)strtoul(l + 1, &e, 10);
    if (*e != '=') return false;
    *val = e + 1;
    return true;
}

static bool values_equal(const char *a, const char *b)
{
    char *ea, *eb;
    double x = strtod(a, &ea), y = strtod(b, &eb);
    if (ea != a && !*ea && eb != b && !*eb)
        return fabs(x - y) <= 1e-6 * fmax(1.0, fmax(fabs(x), fabs(y)));
    return !strcmp(a, b);
}

static void backup_run(void)
{
    lines_t *info = malloc(sizeof *info), *set = malloc(sizeof *set);
    if (!info || !set) { set_state(SB_ERROR, "Brak pamięci"); goto out; }

    if (!capture("$I", '[', info)) info->n = 0;          // opis firmware - nieobowiązkowy
    if (!capture("$$", '$', set)) { set_state(SB_ERROR, "Maszyna nie odesłała ustawień ($$)"); goto out; }

    if (!sdcard_hold()) { set_state(SB_ERROR, "Brak karty SD"); goto out; }
    const char *path = SD_MOUNT_POINT "/" SB_FILE, *old = SD_MOUNT_POINT "/" SB_FILE_OLD;
    struct stat stt;
    if (stat(path, &stt) == 0) {
        remove(old);
        rename(path, old);
    }
    FILE *f = fopen(path, "w");
    if (!f) { sdcard_release(); set_state(SB_ERROR, "Nie można utworzyć pliku na karcie"); goto out; }
    fprintf(f, "; Kopia ustawień grblHAL zapisana przez panel (odczyt $$)\n");
    fprintf(f, "; Przywracanie: Ustawienia > Panel > Przywróć z karty (wysyła tylko różnice)\n");
    for (int i = 0; i < info->n; i++) fprintf(f, "; %s\n", info->l[i]);
    for (int i = 0; i < set->n; i++) fprintf(f, "%s\n", set->l[i]);
    bool ok = !ferror(f);
    ok = (fclose(f) == 0) && ok;
    sdcard_release();
    if (!ok) { set_state(SB_ERROR, "Błąd zapisu na kartę SD"); goto out; }

    char msg[96];
    snprintf(msg, sizeof msg, "Zapisano %d ustawień do %s", set->n, SB_FILE);
    set_state(SB_DONE, msg);
out:
    free(info);
    free(set);
}

static void restore_run(void)
{
    lines_t *file = malloc(sizeof *file), *cur = malloc(sizeof *cur);
    char msg[96];
    if (!file || !cur) { set_state(SB_ERROR, "Brak pamięci"); goto out; }

    // 1. plik z karty
    if (!sdcard_hold()) { set_state(SB_ERROR, "Brak karty SD"); goto out; }
    FILE *f = fopen(SD_MOUNT_POINT "/" SB_FILE, "r");
    if (!f) { sdcard_release(); set_state(SB_ERROR, "Brak pliku " SB_FILE " na karcie"); goto out; }
    char buf[160];
    file->n = 0;
    while (fgets(buf, sizeof buf, f) && file->n < MAXL) {
        size_t n = strlen(buf);
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = 0;
        unsigned id;
        const char *v;
        if (n < LLEN && parse_setting(buf, &id, &v)) strlcpy(file->l[file->n++], buf, LLEN);
    }
    fclose(f);
    sdcard_release();
    if (!file->n) { set_state(SB_ERROR, "Plik nie zawiera ustawień"); goto out; }

    // 2. bieżące ustawienia maszyny - wysyłamy tylko różnice (każdy zapis to kasowanie strony flasha płyty)
    if (!capture("$$", '$', cur)) { set_state(SB_ERROR, "Maszyna nie odesłała ustawień ($$)"); goto out; }

    int unknown = 0, same = 0, total = 0;
    static uint8_t todo[MAXL];
    for (int i = 0; i < file->n; i++) {
        unsigned id, cid;
        const char *v, *cv;
        parse_setting(file->l[i], &id, &v);
        int j;
        for (j = 0; j < cur->n; j++)
            if (parse_setting(cur->l[j], &cid, &cv) && cid == id) break;
        todo[i] = 0;
        if (id == SB_SKIP_ID)         { ESP_LOGW(TAG, "pomijam %s (łącze z panelem)", file->l[i]); same++; }
        else if (j == cur->n)         unknown++;   // tego ustawienia nie ma w obecnym firmware
        else if (values_equal(v, cv)) same++;
        else                          { todo[i] = 1; total++; }
    }

    // 3. wysyłanie po jednej linii
    int done = 0, errors = 0;
    set_progress(0, total);
    for (int i = 0; i < file->n; i++) {
        if (!todo[i]) continue;
        int err = 0;
        int r = send_wait(file->l[i], &err);
        if (r < 0) {
            snprintf(msg, sizeof msg, "Brak odpowiedzi maszyny przy %.40s (%d/%d)", file->l[i], done, total);
            set_state(SB_ERROR, msg);
            settings_refresh();
            goto out;
        }
        if (r == 0) { errors++; ESP_LOGW(TAG, "%s -> error:%d", file->l[i], err); }
        else        ESP_LOGI(TAG, "%s", file->l[i]);
        set_progress(++done, total);
    }
    settings_refresh();

    if (!total) snprintf(msg, sizeof msg, "Ustawienia maszyny są zgodne z kopią (%d)", same);
    else snprintf(msg, sizeof msg, "Przywrócono %d z %d zmian%s", total - errors, total,
                  errors ? " – część odrzucona, patrz log" : "");
    if (unknown) {
        size_t n = strlen(msg);
        snprintf(msg + n, sizeof msg - n, "; pominięto %d nieznanych", unknown);
    }
    set_state(errors ? SB_ERROR : SB_DONE, msg);
out:
    free(file);
    free(cur);
}

static void task(void *arg)
{
    if (arg) restore_run();
    else     backup_run();
    s_task = NULL;
    vTaskDelete(NULL);
}

void sb_init(void)
{
    s_mtx = xSemaphoreCreateMutex();
    grbl_link_add_line_cb(on_line, NULL);
    grbl_link_add_response_cb(on_resp, NULL);
}

static bool start(bool restore, const char **why)
{
    if (sb_busy())              { *why = "Operacja na ustawieniach już trwa"; return false; }
    if (gcode_stream_active())  { *why = "Najpierw zakończ zadanie"; return false; }
    if (!sdcard_mounted())      { *why = "Brak karty SD"; return false; }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_st = (sb_status_t){.state = SB_BUSY, .restore = restore};
    xSemaphoreGive(s_mtx);
    if (xTaskCreate(task, "sb", 6144, restore ? (void *)1 : NULL, 5, &s_task) != pdPASS) {
        set_state(SB_IDLE, NULL);
        *why = "Nie można uruchomić zadania";
        return false;
    }
    return true;
}

bool sb_start_backup(const char **why)  { return start(false, why); }
bool sb_start_restore(const char **why) { return start(true, why); }

bool sb_busy(void)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool b = s_st.state == SB_BUSY;
    xSemaphoreGive(s_mtx);
    return b;
}

void sb_get(sb_status_t *out)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_mtx);
}

void sb_ack(void)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_st.state == SB_DONE || s_st.state == SB_ERROR) s_st.state = SB_IDLE;
    xSemaphoreGive(s_mtx);
}
