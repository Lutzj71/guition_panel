#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Aktualizacja firmware płyty (grblHAL): YMODEM na kartę SD płyty, $REBOOT, bootloader Creality wgrywa plik.
// Opis protokołu: ..\STM32F1xx\docs\panel_board_update.md.

#define BU_MAX_SIZE (480 * 1024)    // aplikacja 0x08007000..0x0807E000

typedef enum { BU_IDLE, BU_BUSY, BU_DONE, BU_ERROR } bu_state_t;

typedef struct {
    bu_state_t state;
    int sent, total;        // bajty wysłane / rozmiar pliku
    char msg[160];          // bieżący krok albo wynik
    char build_old[24], build_new[24];
    char build_cur[24];     // BUILD działającej płyty z $I (poza aktualizacją), "" gdy jeszcze nieznany
} bu_status_t;

void bu_init(void);
// Przejmuje bufor (PSRAM, free() po zakończeniu). false + *why, gdy nie można zacząć (bufor zwalniany).
bool bu_start(uint8_t *img, size_t size, const char **why);
bool bu_busy(void);
// Odczyt BUILD z $I w tle (gdy łącze działa, płyta stoi i nic innego nie korzysta z łącza); wynik w bu_get().build_cur.
void bu_refresh_build(void);
void bu_get(bu_status_t *out);
