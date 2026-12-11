#pragma once

#include <stdbool.h>

// Kopia ustawień grblHAL ($$) na karcie SD panelu i przywracanie z niej.
// Ustawienia maszyny są w pamięci flash płyty; kopia chroni je przed utratą przy wgrywaniu firmware płyty.

#define SB_FILE      "grbl_settings.txt"     // w katalogu głównym karty
#define SB_FILE_OLD  "grbl_settings.bak"     // poprzednia kopia

typedef enum { SB_IDLE, SB_BUSY, SB_DONE, SB_ERROR } sb_state_t;

typedef struct {
    sb_state_t state;
    bool restore;          // false = kopia, true = przywracanie
    int done, total;       // postęp przywracania (linie do wysłania)
    char msg[96];          // wynik po SB_DONE / SB_ERROR
} sb_status_t;

void sb_init(void);
// Uruchamiają operację w tle. Wywołujący sprawdza wcześniej łącze i stan maszyny (Idle/Alarm).
bool sb_start_backup(const char **why);
bool sb_start_restore(const char **why);
bool sb_busy(void);
void sb_get(sb_status_t *out);
void sb_ack(void);         // SB_DONE / SB_ERROR -> SB_IDLE po pokazaniu wyniku
