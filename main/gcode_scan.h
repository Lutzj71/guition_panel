#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "sdcard.h"

// Parser stanu modalnego G-code (G0-G3, G20/21, G90/91, F, S, M3/4/5) oraz analiza pliku z karty SD:
// granice, szacowany czas, liczba linii. Używane do podglądu przed startem i do wznawiania zadania.

typedef struct {
    bool absolute;      // G90 / G91
    bool metric;        // G21 / G20
    bool seen_g91;
    int motion;         // 0..3 = G0..G3
    int spindle;        // 0 = M5, 3 = M3, 4 = M4
    float x, y;         // pozycja robocza [mm]
    float feed;         // mm/min
    float s;            // moc S
} gc_state_t;

typedef struct {
    bool is_move;       // linia przesuwa narzędzie w XY
    bool rapid;         // G0
    bool burn;          // laser świeci (G1-G3, M3/M4, S>0)
    bool arc;
    float x0, y0, x1, y1;
    float cx, cy, r, a0, sweep;   // łuk: środek, promień, kąt początkowy, przemiatanie (CCW > 0) [rad]
    float len;          // długość ruchu [mm]
    float dwell;        // G4 [s]
    float feed, s;      // stan po linii
} gc_move_t;

void gc_init(gc_state_t *st);
// Usuwa komentarze (; oraz (...)) i białe znaki, zamienia na wielkie litery. Zwraca długość albo -1 gdy dłuższa niż max.
int gc_clean_line(const char *in, char *out, int max);
// Stosuje oczyszczoną linię do stanu; opis ruchu (jeśli był) w *mv.
void gc_apply(gc_state_t *st, const char *line, gc_move_t *mv);

// ---- analiza pliku (zadanie w tle) ----
typedef enum { PV_IDLE, PV_RUNNING, PV_DONE, PV_ERROR } pv_state_t;

typedef struct {
    pv_state_t state;
    char name[SD_PATH_MAX];
    int percent;
    char msg[48];           // powód błędu
    uint32_t bytes, lines;  // rozmiar pliku, liczba linii G-code
    uint32_t long_lines;    // linie > 110 znaków (zadanie by je odrzuciło)
    bool has_move, has_burn, relative;
    float minx, miny, maxx, maxy;   // granice wypalania (bez wypalania: wszystkich ruchów)
    float smax;
    float time_s;           // szacunek bez przyspieszeń
    float burn_mm, rapid_mm;
} preview_t;

#define PV_W 256
#define PV_H 256
// Miniatura ścieżki wypalania: PV_W x PV_H, 8 bit alfa (jasność ~ moc S), Y do góry = góra obrazu. NULL gdy brak.
const uint8_t *preview_bitmap(void);

bool preview_start(const char *name);   // ścieżka względem karty; false gdy karta/zadanie zajęte
void preview_cancel(void);
void preview_get(preview_t *out);
