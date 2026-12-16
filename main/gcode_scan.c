#include "gcode_scan.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "settings.h"

static const char *TAG = "scan";

#define LONG_LINE 110

void gc_init(gc_state_t *st)
{
    memset(st, 0, sizeof *st);
    st->absolute = true;
    st->metric = true;
    st->motion = 0;
}

int gc_clean_line(const char *in, char *out, int max)
{
    int n = 0, depth = 0;
    for (; *in; in++) {
        char c = *in;
        if (depth) { if (c == ')') depth--; continue; }
        if (c == '(') { depth = 1; continue; }
        if (c == ';') break;
        if (isspace((unsigned char)c)) continue;
        if (n >= max) return -1;
        out[n++] = (char)toupper((unsigned char)c);
    }
    out[n] = 0;
    return n;
}

// własny parser liczby: strtod czytałby "0X10" jako szesnastkowe
static const char *num(const char *p, float *out)
{
    bool neg = false;
    if (*p == '-') { neg = true; p++; } else if (*p == '+') p++;
    double v = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; digits++; }
    if (*p == '.') {
        p++;
        double f = 0.1;
        while (*p >= '0' && *p <= '9') { v += (*p - '0') * f; f *= 0.1; p++; digits++; }
    }
    if (!digits) return NULL;
    *out = (float)(neg ? -v : v);
    return p;
}

void gc_apply(gc_state_t *st, const char *line, gc_move_t *mv)
{
    memset(mv, 0, sizeof *mv);
    float w[26] = {0};
    bool has[26] = {0};
    int g[8], ng = 0, m[4], nm = 0;
    for (const char *p = line; *p;) {
        char c = *p++;
        if (c < 'A' || c > 'Z') continue;
        float v;
        const char *q = num(p, &v);
        if (!q) continue;
        p = q;
        if (c == 'G') { if (ng < 8) g[ng++] = (int)lroundf(v * 10); }
        else if (c == 'M') { if (nm < 4) m[nm++] = (int)lroundf(v); }
        else if (c != 'N') { w[c - 'A'] = v; has[c - 'A'] = true; }
    }

    bool nonmodal = false;
    for (int i = 0; i < ng; i++) {
        switch (g[i]) {
        case 0: case 10: case 20: case 30: st->motion = g[i] / 10; break;
        case 200: st->metric = false; break;
        case 210: st->metric = true; break;
        case 900: st->absolute = true; break;
        case 910: st->absolute = false; st->seen_g91 = true; break;
        case 40: mv->dwell = has['P' - 'A'] ? w['P' - 'A'] : 0; nonmodal = true; break;
        case 100: case 280: case 300: case 530: case 920: nonmodal = true; break;
        default: break;
        }
    }
    float k = st->metric ? 1.0f : 25.4f;
    for (int i = 0; i < nm; i++) {
        if (m[i] == 3 || m[i] == 4) st->spindle = m[i];
        else if (m[i] == 5) st->spindle = 0;
    }
    if (has['F' - 'A']) st->feed = w['F' - 'A'] * k;
    if (has['S' - 'A']) st->s = w['S' - 'A'];
    mv->feed = st->feed;
    mv->s = st->s;

    bool axis = has['X' - 'A'] || has['Y' - 'A'];
    bool arcw = has['I' - 'A'] || has['J' - 'A'] || has['R' - 'A'];
    if (nonmodal || !(axis || (arcw && st->motion >= 2))) return;

    float x0 = st->x, y0 = st->y, x1 = x0, y1 = y0;
    if (has['X' - 'A']) x1 = st->absolute ? w['X' - 'A'] * k : x0 + w['X' - 'A'] * k;
    if (has['Y' - 'A']) y1 = st->absolute ? w['Y' - 'A'] * k : y0 + w['Y' - 'A'] * k;
    mv->x0 = x0; mv->y0 = y0; mv->x1 = x1; mv->y1 = y1;
    mv->rapid = st->motion == 0;
    mv->burn = st->motion != 0 && st->spindle != 0 && st->s > 0;

    if (st->motion >= 2) {
        float cx, cy;
        if (has['R' - 'A']) {
            float r = w['R' - 'A'] * k, dx = x1 - x0, dy = y1 - y0;
            float d = hypotf(dx, dy);
            if (d < 1e-6f) { st->x = x1; st->y = y1; return; }
            float h = sqrtf(fmaxf(r * r - d * d / 4, 0));
            float sign = ((st->motion == 3) == (r > 0)) ? 1.0f : -1.0f;
            cx = x0 + dx / 2 + sign * h * (-dy / d);
            cy = y0 + dy / 2 + sign * h * (dx / d);
        } else {
            cx = x0 + (has['I' - 'A'] ? w['I' - 'A'] * k : 0);
            cy = y0 + (has['J' - 'A'] ? w['J' - 'A'] * k : 0);
        }
        float r = hypotf(x0 - cx, y0 - cy);
        float a0 = atan2f(y0 - cy, x0 - cx), a1 = atan2f(y1 - cy, x1 - cx);
        float sw = a1 - a0;
        const float TWO_PI = 6.2831853f;
        if (st->motion == 3) { while (sw <= 1e-6f) sw += TWO_PI; }
        else                 { while (sw >= -1e-6f) sw -= TWO_PI; }
        mv->arc = true;
        mv->cx = cx; mv->cy = cy; mv->r = r; mv->a0 = a0; mv->sweep = sw;
        mv->len = r * fabsf(sw);
        mv->is_move = mv->len > 1e-6f;
    } else {
        mv->len = hypotf(x1 - x0, y1 - y0);
        mv->is_move = mv->len > 1e-6f;
    }
    st->x = x1;
    st->y = y1;
}

// ================================================================= analiza pliku

static preview_t s_pv;
static SemaphoreHandle_t s_mtx;
static TaskHandle_t s_task;
static volatile bool s_cancel;
static uint8_t *s_bmp;
static bool s_bmp_ok;
static float s_sc, s_ox, s_oy, s_minx, s_miny;

static void plot(int x, int y, uint8_t v)
{
    if (x < 0 || y < 0 || x >= PV_W || y >= PV_H) return;
    uint8_t *p = &s_bmp[y * PV_W + x];
    if (v > *p) *p = v;
}

static void draw_line(int x0, int y0, int x1, int y1, uint8_t v)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        plot(x0, y0, v);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static int px(float x) { return (int)lroundf(s_ox + (x - s_minx) * s_sc); }
static int py(float y) { return PV_H - 1 - (int)lroundf(s_oy + (y - s_miny) * s_sc); }

static void render_move(const gc_move_t *mv, float smax)
{
    float k = smax > 0 ? mv->s / smax : 1;
    if (k > 1) k = 1;
    uint8_t v = (uint8_t)(40 + 215 * k);
    if (!mv->arc) { draw_line(px(mv->x0), py(mv->y0), px(mv->x1), py(mv->y1), v); return; }
    int n = (int)(mv->len * s_sc / 2) + 2;
    if (n > 256) n = 256;
    int lx = px(mv->x0), ly = py(mv->y0);
    for (int i = 1; i <= n; i++) {
        float a = mv->a0 + mv->sweep * i / n;
        int x = px(mv->cx + mv->r * cosf(a)), y = py(mv->cy + mv->r * sinf(a));
        draw_line(lx, ly, x, y, v);
        lx = x; ly = y;
    }
}

const uint8_t *preview_bitmap(void) { return s_bmp_ok ? s_bmp : NULL; }

static void pv_set(void (*fn)(preview_t *, void *), void *arg)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    fn(&s_pv, arg);
    xSemaphoreGive(s_mtx);
}

static void set_percent(preview_t *p, void *a) { p->percent = *(int *)a; }
static void set_result(preview_t *p, void *a) { *p = *(preview_t *)a; }

static void bounds_add(float *minx, float *miny, float *maxx, float *maxy, bool *any, float x, float y)
{
    if (!*any) { *minx = *maxx = x; *miny = *maxy = y; *any = true; return; }
    if (x < *minx) *minx = x;
    if (x > *maxx) *maxx = x;
    if (y < *miny) *miny = y;
    if (y > *maxy) *maxy = y;
}

// granice łuku: punkty końcowe i skrajne punkty koła leżące w przemiataniu
static void arc_bounds(const gc_move_t *mv, float *minx, float *miny, float *maxx, float *maxy, bool *any)
{
    bounds_add(minx, miny, maxx, maxy, any, mv->x0, mv->y0);
    bounds_add(minx, miny, maxx, maxy, any, mv->x1, mv->y1);
    if (!mv->arc) return;
    for (int q = 0; q < 4; q++) {
        float a = q * 1.5707963f;
        float rel = mv->sweep > 0 ? a - mv->a0 : mv->a0 - a;
        while (rel < 0) rel += 6.2831853f;
        while (rel >= 6.2831853f) rel -= 6.2831853f;
        if (rel <= fabsf(mv->sweep))
            bounds_add(minx, miny, maxx, maxy, any, mv->cx + mv->r * cosf(a), mv->cy + mv->r * sinf(a));
    }
}

static void scan_task(void *arg)
{
    preview_t r;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    r = s_pv;
    xSemaphoreGive(s_mtx);

    char path[sizeof r.name + 16];
    snprintf(path, sizeof path, SD_MOUNT_POINT "/%s", r.name);
    FILE *f = sdcard_hold() ? fopen(path, "r") : NULL;
    if (!f) {
        if (sdcard_mounted()) sdcard_release();
        snprintf(r.msg, sizeof r.msg, "nie można otworzyć pliku");
        r.state = PV_ERROR;
        pv_set(set_result, &r);
        s_task = NULL;
        vTaskDelete(NULL);
    }

    float rapid = 0, v;
    if (settings_get_id(110, &v)) rapid = v;
    if (settings_get_id(111, &v) && (rapid <= 0 || v < rapid)) rapid = v;
    if (rapid <= 0) rapid = 5000;

    if (!s_bmp) s_bmp = heap_caps_malloc(PV_W * PV_H, MALLOC_CAP_SPIRAM);
    s_bmp_ok = false;
    gc_state_t st;
    gc_init(&st);
    gc_move_t mv;
    char raw[256], cl[256];
    bool any_b = false, any_all = false;
    float bx0 = 0, by0 = 0, bx1 = 0, by1 = 0, ax0 = 0, ay0 = 0, ax1 = 0, ay1 = 0;
    double t = 0;
    int pct_last = -1;

    for (int pass = 0; pass < 2 && !s_cancel; pass++) {
        if (pass == 1) {
            // drugi przebieg: miniatura w granicach wypalania
            if (!any_all || !s_bmp) break;
            float w = (any_b ? bx1 - bx0 : ax1 - ax0), hh = (any_b ? by1 - by0 : ay1 - ay0);
            const float avail = PV_W - 12;
            s_sc = 1e9f;
            if (w > 1e-6f) s_sc = avail / w;
            if (hh > 1e-6f && avail / hh < s_sc) s_sc = avail / hh;
            if (s_sc > 1e8f) s_sc = 1;
            s_minx = any_b ? bx0 : ax0; s_miny = any_b ? by0 : ay0;
            s_ox = (PV_W - w * s_sc) / 2;
            s_oy = (PV_H - hh * s_sc) / 2;
            memset(s_bmp, 0, PV_W * PV_H);
            s_bmp_ok = false;
            fseek(f, 0, SEEK_SET);
            gc_init(&st);
            pct_last = -1;
        }
        while (fgets(raw, sizeof raw, f)) {
            if (s_cancel) break;
            if (raw[0] == '%') continue;
            int n = gc_clean_line(raw, cl, sizeof cl - 1);
            if (n <= 0) continue;
            if (pass == 0) {
                if (n > LONG_LINE) r.long_lines++;
                r.lines++;
            }
            gc_apply(&st, cl, &mv);
            if (pass == 1) {
                if (mv.is_move && mv.burn) render_move(&mv, r.smax);
            } else {
            if (mv.dwell > 0) t += mv.dwell;
            if (mv.is_move) {
                arc_bounds(&mv, &ax0, &ay0, &ax1, &ay1, &any_all);
                if (mv.burn) {
                    arc_bounds(&mv, &bx0, &by0, &bx1, &by1, &any_b);
                    r.burn_mm += mv.len;
                    if (mv.s > r.smax) r.smax = mv.s;
                } else if (mv.rapid) r.rapid_mm += mv.len;
                float fr = mv.rapid ? rapid : (mv.feed > 0 ? mv.feed : 1000);
                t += mv.len / (fr / 60.0f);
            }
            }
            int pct = (int)((uint64_t)ftell(f) * 50 / (r.bytes ? r.bytes : 1)) + pass * 50;
            if (pct != pct_last) { pct_last = pct; pv_set(set_percent, &pct); }
        }
    }
    if (!s_cancel && any_all && s_bmp) s_bmp_ok = true;
    bool bad = ferror(f);
    fclose(f);
    sdcard_release();

    r.relative = st.seen_g91;
    r.has_move = any_all;
    r.has_burn = any_b;
    r.minx = any_b ? bx0 : ax0; r.miny = any_b ? by0 : ay0;
    r.maxx = any_b ? bx1 : ax1; r.maxy = any_b ? by1 : ay1;
    r.time_s = (float)t;
    r.percent = 100;
    if (s_cancel) r.state = PV_IDLE;
    else if (bad) { r.state = PV_ERROR; snprintf(r.msg, sizeof r.msg, "błąd odczytu karty"); }
    else r.state = PV_DONE;
    pv_set(set_result, &r);
    ESP_LOGI(TAG, "%s: %u linii, %.1f x %.1f mm, ~%d s", r.name, (unsigned)r.lines,
             (double)(r.maxx - r.minx), (double)(r.maxy - r.miny), (int)r.time_s);
    s_task = NULL;
    vTaskDelete(NULL);
}

bool preview_start(const char *name)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    if (s_task || !sdcard_mounted()) return false;
    char path[SD_PATH_MAX + 16];
    snprintf(path, sizeof path, SD_MOUNT_POINT "/%s", name);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fclose(f);

    preview_t p;
    memset(&p, 0, sizeof p);
    p.state = PV_RUNNING;
    strncpy(p.name, name, sizeof p.name - 1);
    p.bytes = size > 0 ? (uint32_t)size : 0;
    pv_set(set_result, &p);
    s_cancel = false;
    if (xTaskCreate(scan_task, "scan", 6144, NULL, 3, &s_task) != pdPASS) {
        p.state = PV_ERROR;
        snprintf(p.msg, sizeof p.msg, "brak pamięci");
        pv_set(set_result, &p);
        return false;
    }
    return true;
}

void preview_cancel(void)
{
    s_cancel = true;
}

void preview_get(preview_t *out)
{
    if (!s_mtx) { memset(out, 0, sizeof *out); return; }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *out = s_pv;
    xSemaphoreGive(s_mtx);
}
