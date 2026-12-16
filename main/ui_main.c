#include <stdio.h>
#include <string.h>

#include "gcode_stream.h"
#include "ui_common.h"

static lv_obj_t *pill, *mpg_btn, *mpg_dot, *mpg_lbl;
static lv_obj_t *x_lbl, *y_lbl, *mach_lbl, *feed_lbl, *pwr_lbl, *laser_dot, *laser_lbl;
static lv_obj_t *relay_sw;
static lv_obj_t *resume_row, *resume_lbl;

// Przekaźnik zasilania głowicy: wyjście NOZ płyty (PA1) = spindle enable grblHAL (płyta laser_ctrl).
// M3 S0 zwiera przekaźnik bez świecenia (tryb lasera $32=1), M5 go puszcza. Stan przełącznika
// pochodzi z raportu (pole A:S/A:C), więc zgadza się też po M3/M5 z zadania albo z komputera.
#define RELAY_ON_CMD  "M3 S0"
#define RELAY_OFF_CMD "M5"

static grbl_status_t cur;

static void mpg_cb(lv_event_t *e)
{
    grbl_mpg_toggle();
    ui_toast("Przełączam sterowanie…");
}

static void home_cb(lv_event_t *e)
{
    if (!ui_can_command(&cur)) return;
    grbl_send_line("$H");
}

static void zero_cb(lv_event_t *e)
{
    if (!ui_can_command(&cur)) return;
    grbl_send_line("G10 L20 P0 X0 Y0");
}

static void relay_cb(lv_event_t *e)
{
    if (!ui_can_command(&cur)) return;
    if (gcode_stream_active()) { ui_toast("Najpierw zakończ zadanie"); return; }
    bool on = !cur.laser_on;
    if (!grbl_send_line(on ? RELAY_ON_CMD : RELAY_OFF_CMD)) { ui_toast("Nie udało się wysłać komendy"); return; }
    ui_toast(on ? "Włączam zasilanie głowicy…" : "Wyłączam zasilanie głowicy…");
}

// Wznowienie przerwanego zadania: pierwsze dotknięcie uzbraja (4 s), drugie startuje.
static void resume_cb(lv_event_t *e)
{
    static uint32_t armed_at;
    if (!ui_can_command(&cur)) return;
    if (!armed_at || lv_tick_elaps(armed_at) > 4000) {
        armed_at = lv_tick_get() | 1;
        ui_toast("Sprawdź materiał i pozycję zerową (maszyna jedzie na miejsce przerwania z wyłączonym laserem). Dotknij ponownie.");
        return;
    }
    armed_at = 0;
    const char *why = NULL;
    if (gcode_stream_resume_job(&why)) ui_goto(SCR_RUN);
    else ui_toast("%s", why ? why : "Nie można wznowić");
}

static void forget_cb(lv_event_t *e)
{
    gcode_stream_resume_forget();
}

static void nav_cb(lv_event_t *e)
{
    ui_goto((ui_scr_t)(intptr_t)lv_event_get_user_data(e));
}

static lv_obj_t *tile(lv_obj_t *grid, const char *icon, const char *text, lv_event_cb_t cb, void *user, int col, int span, int row)
{
    lv_obj_t *b = ui_button(grid, NULL, ui_f20, cb, user);
    lv_obj_set_grid_cell(b, LV_GRID_ALIGN_STRETCH, col, span, LV_GRID_ALIGN_STRETCH, row, 1);
    lv_obj_t *i = lv_label_create(b);
    lv_label_set_text(i, icon);
    lv_obj_set_style_text_font(i, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(i, C_AMBER, 0);
    lv_obj_t *t = lv_label_create(b);
    lv_label_set_text(t, text);
    lv_obj_set_style_text_font(t, ui_f20, 0);
    return b;
}

static lv_obj_t *small_card(lv_obj_t *row, const char *caption, lv_obj_t **value)
{
    lv_obj_t *c = ui_card(row);
    lv_obj_set_flex_grow(c, 1);
    lv_obj_set_style_pad_ver(c, 14, 0);
    lv_obj_set_style_pad_hor(c, 18, 0);
    lv_obj_set_style_pad_row(c, 4, 0);
    ui_label(c, caption, ui_f16, C_MUTED);
    *value = ui_label(c, "0", ui_f32, C_TEXT);
    return c;
}

lv_obj_t *ui_main_create(void)
{
    lv_obj_t *scr = ui_new_screen();

    lv_obj_t *hdr = ui_row(scr, 64);
    pill = ui_pill(hdr);
    lv_obj_t *sub = ui_label(hdr, "Laser 2D", ui_f16, C_MUTED);
    lv_obj_set_flex_grow(sub, 1);
    mpg_btn = ui_button(hdr, NULL, ui_f16, mpg_cb, NULL);
    lv_obj_set_height(mpg_btn, 64);
    lv_obj_set_style_pad_hor(mpg_btn, 18, 0);
    lv_obj_set_flex_flow(mpg_btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(mpg_btn, 10, 0);
    mpg_dot = ui_dot(mpg_btn, 11, C_DIM);
    mpg_lbl = ui_label(mpg_btn, "—", ui_f16, C_TEXT);

    // pozycja robocza
    lv_obj_t *pos = ui_card(scr);
    lv_obj_set_flex_grow(pos, 1);
    lv_obj_set_flex_align(pos, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    ui_label(pos, "POZYCJA ROBOCZA · mm", ui_f16, C_MUTED);
    lv_obj_t *rx = ui_row(pos, 0);
    ui_label(rx, "X", ui_f32, C_AMBER);
    x_lbl = ui_label(rx, "0.000", ui_f68, C_TEXT);
    lv_obj_t *ry = ui_row(pos, 0);
    ui_label(ry, "Y", ui_f32, C_AMBER);
    y_lbl = ui_label(ry, "0.000", ui_f68, C_TEXT);
    mach_lbl = ui_label(pos, "Maszyna: –", ui_f16, C_MUTED);

    // posuw / moc
    lv_obj_t *cards = ui_row(scr, 0);
    small_card(cards, "POSUW · mm/min", &feed_lbl);
    small_card(cards, "MOC LASERA", &pwr_lbl);

    lv_obj_t *lrow = ui_card(scr);
    lv_obj_set_style_pad_ver(lrow, 0, 0);
    lv_obj_set_height(lrow, 60);
    lv_obj_set_flex_flow(lrow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(lrow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(lrow, 12, 0);
    laser_dot = ui_dot(lrow, 14, C_DIM);
    laser_lbl = ui_label(lrow, "Laser wyłączony", ui_f20, C_MUTED);
    lv_obj_set_flex_grow(laser_lbl, 1);

    // przełącznik zasilania modułu (przekaźnik) – klika cały przycisk
    lv_obj_t *rb = ui_button(lrow, NULL, ui_f16, relay_cb, NULL);
    lv_obj_set_height(rb, 48);
    lv_obj_set_style_pad_hor(rb, 14, 0);
    lv_obj_set_flex_flow(rb, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(rb, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(rb, 10, 0);
    ui_label(rb, "Zasilanie", ui_f16, C_TEXT);
    relay_sw = lv_switch_create(rb);
    lv_obj_set_size(relay_sw, 56, 30);
    lv_obj_clear_flag(relay_sw, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(relay_sw, C_LINE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(relay_sw, C_AMBER, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(relay_sw, C_MUTED, LV_PART_KNOB);
    lv_obj_set_style_bg_color(relay_sw, C_ON_AMBER, LV_PART_KNOB | LV_STATE_CHECKED);

    // przerwane zadanie (widoczne tylko, gdy w pamięci jest zapis wznowienia)
    resume_row = ui_card(scr);
    lv_obj_set_style_pad_all(resume_row, 12, 0);
    lv_obj_set_flex_flow(resume_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(resume_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(resume_row, 10, 0);
    lv_obj_set_style_border_width(resume_row, 1, 0);
    lv_obj_set_style_border_color(resume_row, C_AMBER, 0);
    resume_lbl = ui_label(resume_row, "", ui_f16, C_TEXT);
    lv_obj_set_flex_grow(resume_lbl, 1);
    lv_label_set_long_mode(resume_lbl, LV_LABEL_LONG_DOT);
    lv_obj_t *rbtn = ui_button(resume_row, LV_SYMBOL_PLAY " Wznów", ui_f16, resume_cb, NULL);
    lv_obj_set_height(rbtn, 56);
    ui_button_accent(rbtn);
    lv_obj_t *fbtn = ui_button(resume_row, LV_SYMBOL_CLOSE, ui_f16, forget_cb, NULL);
    lv_obj_set_size(fbtn, 56, 56);
    lv_obj_add_flag(resume_row, LV_OBJ_FLAG_HIDDEN);

    // przyciskii
    static lv_coord_t col_dsc[] = {LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};
    static lv_coord_t row_dsc[] = {LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};
    lv_obj_t *grid = lv_obj_create(scr);
    lv_obj_remove_style_all(grid);
    lv_obj_set_width(grid, LV_PCT(100));
    lv_obj_set_height(grid, 270);
    lv_obj_set_style_pad_gap(grid, 12, 0);
    lv_obj_set_layout(grid, LV_LAYOUT_GRID);
    lv_obj_set_grid_dsc_array(grid, col_dsc, row_dsc);
    tile(grid, LV_SYMBOL_HOME, "Bazuj", home_cb, NULL, 0, 1, 0);
    tile(grid, LV_SYMBOL_SHUFFLE, "Ruch", nav_cb, (void *)(intptr_t)SCR_JOG, 1, 1, 0);
    tile(grid, LV_SYMBOL_GPS, "Zero XY", zero_cb, NULL, 0, 1, 1);
    tile(grid, LV_SYMBOL_SD_CARD, "Pliki", nav_cb, (void *)(intptr_t)SCR_FILES, 1, 1, 1);
    tile(grid, LV_SYMBOL_SETTINGS, "Ustawienia", nav_cb, (void *)(intptr_t)SCR_SETTINGS, 0, 2, 2);
    return scr;
}

void ui_main_update(const grbl_status_t *st)
{
    cur = *st;
    char b[48];
    ui_pill_set(pill, st);

    if (st->mpg == 1)      { lv_obj_set_style_bg_color(mpg_dot, C_AMBER, 0); lv_label_set_text(mpg_lbl, "Panel steruje"); }
    else if (st->mpg == 0) { lv_obj_set_style_bg_color(mpg_dot, C_BLUE, 0);  lv_label_set_text(mpg_lbl, "Komputer steruje"); }
    else                   { lv_obj_set_style_bg_color(mpg_dot, C_DIM, 0);   lv_label_set_text(mpg_lbl, "Sterowanie: ?"); }

    ui_fmt_mm(b, sizeof b, st->wx); lv_label_set_text(x_lbl, b);
    ui_fmt_mm(b, sizeof b, st->wy); lv_label_set_text(y_lbl, b);
    snprintf(b, sizeof b, "Maszyna: %.3f · %.3f", (double)st->mx, (double)st->my);
    lv_label_set_text(mach_lbl, b);

    snprintf(b, sizeof b, "%d", (int)st->feed);
    lv_label_set_text(feed_lbl, b);
    snprintf(b, sizeof b, "S%d", (int)st->spindle);
    lv_label_set_text(pwr_lbl, b);

    gs_resume_t rr;
    bool show = gcode_stream_resume_info(&rr) && !gcode_stream_active();
    if (show) {
        char t[SD_PATH_MAX + 64];
        snprintf(t, sizeof t, "Przerwane zadanie: %s\nwznowienie od linii %u", rr.name, (unsigned)rr.line);
        if (strcmp(lv_label_get_text(resume_lbl), t)) lv_label_set_text(resume_lbl, t);
        lv_obj_clear_flag(resume_row, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(resume_row, LV_OBJ_FLAG_HIDDEN);
    }

    ui_laser_set(laser_dot, laser_lbl, st);
    if (!st->stale && st->laser_on) lv_obj_add_state(relay_sw, LV_STATE_CHECKED);
    else                            lv_obj_clear_state(relay_sw, LV_STATE_CHECKED);
}
