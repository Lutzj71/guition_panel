#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"

#include "gcode_scan.h"
#include "gcode_stream.h"
#include "sdcard.h"
#include "settings.h"
#include "ui_common.h"
#include "wifi_mgr.h"

#define MAX_FILES 64

static sd_file_t *files;          // w pamięci stałej, żeby nie obciążać stosu LVGL
static int nfiles;
static lv_obj_t *list, *info_lbl, *modal;
static lv_obj_t *m_info, *m_warn, *m_frame_lbl, *m_thumb;
static lv_img_dsc_t m_img;
static int m_shown;      // czy wyniki analizy już wstawiono do okna
static char chosen[SD_PATH_MAX];  // wybrany plik: ścieżka względem karty
static char cwd[SD_PATH_MAX];     // bieżący katalog względem karty ("" = główny)
static lv_obj_t *path_lbl;
static grbl_status_t cur;
static uint32_t s_sig;

static void refresh_list(void);

static void close_modal(void)
{
    preview_cancel();
    if (modal) { lv_obj_del(modal); modal = NULL; }
}

static void cancel_cb(lv_event_t *e) { close_modal(); }

static void start_cb(lv_event_t *e)
{
    const char *why = NULL;
    preview_t pv;
    preview_get(&pv);
    if (pv.state == PV_DONE && pv.long_lines) { ui_toast("Plik ma linie dłuższe niż 110 znaków – popraw plik"); return; }
    close_modal();
    if (gcode_stream_start(chosen, &why)) ui_goto(SCR_RUN);
    else ui_toast("%s", why ? why : "Nie można uruchomić");
}

static void frame_cb(lv_event_t *e)
{
    if (cur.state_id == GRBL_ST_JOG) {          // drugie dotknięcie przerywa obrys
        grbl_send_realtime((char)0x85);
        ui_toast("Obrys przerwany");
        return;
    }
    preview_t p;
    preview_get(&p);
    if (p.state != PV_DONE || !p.has_move) { ui_toast("Brak danych o wymiarach pliku"); return; }
    if (p.relative) { ui_toast("Plik używa G91 – obrys niedostępny"); return; }
    if (!ui_can_command(&cur)) return;
    if (cur.state_id != GRBL_ST_IDLE) { ui_toast("Maszyna nie jest w stanie Idle"); return; }
    const int F = 3000;       // mm/min, laser nie świeci (jog nie włącza lasera)
    char b[96];
    float x0 = p.minx, y0 = p.miny, x1 = p.maxx, y1 = p.maxy;
    const float c[5][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}, {x0, y0}};
    for (int i = 0; i < 5; i++) {
        snprintf(b, sizeof b, "$J=G90 G21 X%.3f Y%.3f F%d", (double)c[i][0], (double)c[i][1], F);
        if (!grbl_send_line(b)) { ui_toast("Nie udało się wysłać obrysu"); return; }
    }
    snprintf(b, sizeof b, "$J=G90 G21 X%.3f Y%.3f F%d", (double)cur.wx, (double)cur.wy, F);
    grbl_send_line(b);
    ui_toast("Obrys: laser wyłączony, wracam na pozycję startową");
}

static void fmt_time(char *b, size_t n, float s)
{
    int t = (int)(s + 0.5f);
    if (t >= 3600) snprintf(b, n, "%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
    else snprintf(b, n, "%d:%02d", t / 60, t % 60);
}

// Uzupełnia okno wynikami analizy pliku (wywoływane z ui_files_update).
static void modal_refresh(void)
{
    if (!modal) return;
    preview_t p;
    preview_get(&p);
    char b[640], t[24];
    if (p.state == PV_RUNNING) {
        snprintf(b, sizeof b, "Analizuję plik… %d%%", p.percent);
        lv_label_set_text(m_info, b);
        return;
    }
    if (m_shown) return;
    if (p.state == PV_ERROR) { snprintf(b, sizeof b, "Analiza nieudana: %s", p.msg); lv_label_set_text(m_info, b); m_shown = 1; return; }
    if (p.state != PV_DONE) return;
    m_shown = 1;
    fmt_time(t, sizeof t, p.time_s);
    if (p.has_move)
        snprintf(b, sizeof b, "Wymiary: %.1f × %.1f mm\nCzas (szacunek): %s\nLinii: %u · moc maks. S%d",
                 (double)(p.maxx - p.minx), (double)(p.maxy - p.miny), t, (unsigned)p.lines, (int)p.smax);
    else
        snprintf(b, sizeof b, "Plik nie zawiera ruchów w XY (linii: %u)", (unsigned)p.lines);
    lv_label_set_text(m_info, b);
    const uint8_t *bmp = preview_bitmap();
    if (bmp && p.has_burn) {
        memset(&m_img, 0, sizeof m_img);
        m_img.header.cf = LV_IMG_CF_ALPHA_8BIT;
        m_img.header.w = PV_W;
        m_img.header.h = PV_H;
        m_img.data_size = PV_W * PV_H;
        m_img.data = bmp;
        lv_obj_t *im = lv_img_create(m_thumb);
        lv_img_set_src(im, &m_img);
        lv_obj_set_style_img_recolor(im, C_AMBER, 0);
        lv_obj_set_style_img_recolor_opa(im, LV_OPA_COVER, 0);
        lv_obj_clear_flag(m_thumb, LV_OBJ_FLAG_HIDDEN);
    }
    b[0] = 0;
    if (p.relative) strcat(b, "Plik używa G91 (ruchy względne) – wymiary mogą być niedokładne.\n");
    if (p.long_lines) {
        char w[100];
        snprintf(w, sizeof w, "%u linii dłuższych niż 110 znaków – zadanie zostanie przerwane!\n", (unsigned)p.long_lines);
        strcat(b, w);
    }
    // ostrzeżenia o ustawieniach maszyny (z pamięci podręcznej $$)
    float v;
    if (settings_get_id(32, &v) && (int)v != 1)
        strcat(b, "Tryb lasera ($32) wyłączony – laser nie gaśnie na przejazdach!\n");
    if (settings_get_id(22, &v) && !((int)v & 1))
        strcat(b, "Bazowanie wyłączone ($22) – pozycja maszyny nie jest zweryfikowana.\n");
    if (cur.ov_feed != 100 || cur.ov_spindle != 100)
        strcat(b, "Korekta posuwu lub mocy różna od 100% – sprawdź przed startem.\n");
    if (cur.stale || cur.mpg == 0)
        strcat(b, "Brak łączności z maszyną lub steruje komputer – start będzie odrzucony.\n");
    lv_label_set_text(m_warn, b);
}

// Ścieżka wpisu `name` w bieżącym katalogu; false, gdy nie mieści się w SD_PATH_MAX.
static bool join_path(char *out, size_t n, const char *name)
{
    int w = cwd[0] ? snprintf(out, n, "%s/%s", cwd, name) : snprintf(out, n, "%s", name);
    return w > 0 && (size_t)w < n;
}

static void go_up(void)
{
    char *slash = strrchr(cwd, '/');
    if (slash) *slash = 0; else cwd[0] = 0;
}

static void entry_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (modal) return;
    if (i == -1) { go_up(); refresh_list(); return; }
    if (i < 0 || i >= nfiles) return;
    if (files[i].is_dir) {
        char p[SD_PATH_MAX];
        if (!join_path(p, sizeof p, files[i].name)) { ui_toast("Zbyt długa ścieżka"); return; }
        strcpy(cwd, p);
        refresh_list();
        return;
    }
    if (!join_path(chosen, sizeof chosen, files[i].name)) { ui_toast("Zbyt długa ścieżka"); return; }

    modal = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(modal);
    lv_obj_set_size(modal, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(modal, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(modal, LV_OPA_70, 0);
    lv_obj_add_flag(modal, LV_OBJ_FLAG_CLICKABLE);      // przechwytuje dotyk
    lv_obj_t *box = ui_card(modal);
    lv_obj_set_width(box, 420);
    lv_obj_center(box);
    lv_obj_set_style_bg_color(box, C_CARD, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_border_color(box, C_LINE, 0);
    lv_obj_set_style_pad_row(box, 14, 0);
    ui_label(box, "Uruchomić plik?", ui_f24, C_TEXT);
    lv_obj_t *n = ui_label(box, chosen, ui_f20, C_AMBER);
    lv_obj_set_width(n, LV_PCT(100));
    lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);
    m_info = ui_label(box, "Analizuję plik…", ui_f16, C_TEXT);
    lv_obj_set_width(m_info, LV_PCT(100));
    lv_label_set_long_mode(m_info, LV_LABEL_LONG_WRAP);
    m_thumb = lv_obj_create(box);
    lv_obj_remove_style_all(m_thumb);
    lv_obj_set_size(m_thumb, LV_PCT(100), PV_H + 8);
    lv_obj_set_style_bg_color(m_thumb, C_BTN, 0);
    lv_obj_set_style_bg_opa(m_thumb, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(m_thumb, 12, 0);
    lv_obj_set_flex_flow(m_thumb, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(m_thumb, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(m_thumb, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(m_thumb, LV_OBJ_FLAG_HIDDEN);
    m_warn = ui_label(box, "", ui_f16, C_RED_TXT);
    lv_obj_set_width(m_warn, LV_PCT(100));
    lv_label_set_long_mode(m_warn, LV_LABEL_LONG_WRAP);
    lv_obj_t *w = ui_label(box, "Upewnij się, że materiał jest położony, ognisko ustawione, a laser skierowany na stół. "
                                "Pozycja zerowa to bieżąca pozycja robocza.", ui_f16, C_MUTED);
    lv_obj_set_width(w, LV_PCT(100));
    lv_label_set_long_mode(w, LV_LABEL_LONG_WRAP);
    lv_obj_t *fr = ui_button(box, NULL, ui_f20, frame_cb, NULL);
    lv_obj_set_width(fr, LV_PCT(100));
    lv_obj_set_height(fr, 64);
    m_frame_lbl = lv_label_create(fr);
    lv_label_set_text(m_frame_lbl, LV_SYMBOL_GPS "  Obrys (laser wyłączony)");
    lv_obj_t *row = ui_row(box, 76);
    lv_obj_t *c = ui_button(row, "Anuluj", ui_f20, cancel_cb, NULL);
    lv_obj_set_flex_grow(c, 1); lv_obj_set_height(c, 76);
    lv_obj_t *s = ui_button(row, LV_SYMBOL_PLAY "  Start", ui_f20, start_cb, NULL);
    lv_obj_set_flex_grow(s, 1); lv_obj_set_height(s, 76);
    ui_button_accent(s);
    m_shown = 0;
    if (!preview_start(chosen)) lv_label_set_text(m_info, "Nie można przeanalizować pliku.");
}

static void rescan_cb(lv_event_t *e)
{
    if (!sdcard_mounted() && !sdcard_mount()) ui_toast("Nie wykryto karty SD");
    s_sig = sdcard_generation();
    refresh_list();
}

static void size_text(char *b, size_t n, uint32_t sz)
{
    if (sz < 1024) snprintf(b, n, "%u B", (unsigned)sz);
    else if (sz < 1024 * 1024) snprintf(b, n, "%.1f kB", sz / 1024.0);
    else snprintf(b, n, "%.1f MB", sz / 1048576.0);
}

static void add_row(const char *icon, const char *name, lv_color_t name_col, const char *right_text, int idx)
{
    lv_obj_t *r = ui_button(list, NULL, ui_f20, entry_cb, (void *)(intptr_t)idx);
    lv_obj_set_width(r, LV_PCT(100));
    lv_obj_set_height(r, 76);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_hor(r, 18, 0);
    lv_obj_set_style_pad_column(r, 12, 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(r, 0, 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_style_border_color(r, C_DIV, 0);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_label(r, icon, ui_f20, C_AMBER);
    lv_obj_t *n = ui_label(r, name, ui_f20, name_col);
    lv_obj_set_flex_grow(n, 1);
    lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);
    if (right_text) ui_label(r, right_text, ui_f16, C_MUTED);
}

static void refresh_list(void)
{
    lv_obj_clean(list);
    if (!files) files = heap_caps_malloc(sizeof(sd_file_t) * MAX_FILES, MALLOC_CAP_DEFAULT);

    if (!sdcard_mounted()) {
        cwd[0] = 0;
        nfiles = 0;
        lv_label_set_text(path_lbl, "");
        lv_obj_t *l = ui_label(list, "Brak karty SD.\nWłóż kartę - zostanie wykryta automatycznie.", ui_f20, C_MUTED);
        lv_obj_set_width(l, LV_PCT(100));
        lv_obj_set_style_pad_all(l, 24, 0);
        return;
    }

    nfiles = files ? sdcard_list(cwd, files, MAX_FILES) : 0;
    char p[SD_PATH_MAX + 8];
    snprintf(p, sizeof p, "/%s", cwd);
    lv_label_set_text(path_lbl, p);

    if (cwd[0]) add_row(LV_SYMBOL_LEFT, "..  (katalog wyżej)", C_MUTED, NULL, -1);
    if (nfiles == 0) {
        lv_obj_t *l = ui_label(list, "Brak podkatalogów ani plików G-code (.nc .gcode .gc .ngc .tap .txt) w tym katalogu.", ui_f20, C_MUTED);
        lv_obj_set_width(l, LV_PCT(100));
        lv_obj_set_style_pad_all(l, 24, 0);
        return;
    }
    for (int i = 0; i < nfiles; i++) {
        if (files[i].is_dir) {
            add_row(LV_SYMBOL_DIRECTORY, files[i].name, C_TEXT, LV_SYMBOL_RIGHT, i);
        } else {
            char sz[24];
            size_text(sz, sizeof sz, files[i].size);
            add_row(LV_SYMBOL_FILE, files[i].name, C_TEXT, sz, i);
        }
    }
}

lv_obj_t *ui_files_create(void)
{
    lv_obj_t *scr = ui_new_screen();
    lv_obj_t *right;
    ui_header(scr, "Karta SD", SCR_MAIN, &right);
    lv_obj_t *rb = ui_button(right, LV_SYMBOL_REFRESH, ui_f24, rescan_cb, NULL);
    lv_obj_set_size(rb, 64, 64);

    path_lbl = ui_label(scr, "", ui_f16, C_MUTED);
    lv_obj_set_width(path_lbl, LV_PCT(100));
    lv_label_set_long_mode(path_lbl, LV_LABEL_LONG_DOT);

    lv_obj_t *card = lv_obj_create(scr);
    lv_obj_remove_style_all(card);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_flex_grow(card, 1);
    lv_obj_set_style_bg_color(card, C_CARD, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_scroll_dir(card, LV_DIR_VER);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    list = card;

    info_lbl = ui_label(scr, "", ui_f16, C_MUTED);
    lv_obj_set_width(info_lbl, LV_PCT(100));
    lv_label_set_long_mode(info_lbl, LV_LABEL_LONG_WRAP);

    modal = NULL;
    cwd[0] = 0;
    s_sig = sdcard_generation();     // montowaniem zajmuje się zadanie nadzoru (sdcard_init)
    refresh_list();
    return scr;
}

void ui_files_update(const grbl_status_t *st)
{
    cur = *st;
    modal_refresh();
    if (modal && m_frame_lbl)
        lv_label_set_text(m_frame_lbl, st->state_id == GRBL_ST_JOG ? LV_SYMBOL_STOP "  Przerwij obrys"
                                                                    : LV_SYMBOL_GPS "  Obrys (laser wyłączony)");
    wifi_info_t wi;
    wifi_mgr_info(&wi);
    char b[96];
    if (wi.connected) snprintf(b, sizeof b, "Wgrywanie z komputera: otwórz http://%s/ w przeglądarce", wi.ip);
    else snprintf(b, sizeof b, "Wgrywanie plików przez Wi-Fi: połącz panel z siecią (Ustawienia › Panel › Wi-Fi).");
    lv_label_set_text(info_lbl, b);

    // wyjęcie / włożenie (także zamiana karty) - wracamy do katalogu głównego nowej karty
    uint32_t sig = sdcard_generation();
    if (sig != s_sig) {
        s_sig = sig;
        cwd[0] = 0;
        close_modal();               // okno "Uruchomić plik?" dotyczyło poprzedniej karty
        ui_toast("%s", sdcard_mounted() ? "Wykryto kartę SD" : "Karta SD wyjęta");
        refresh_list();
    }
}
