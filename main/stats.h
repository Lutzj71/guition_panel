#pragma once

#include <stdint.h>

// Liczniki pracy zapisywane w NVS: czas świecenia lasera, czas zasilania głowicy, czas zadań, liczba ukończonych zadań.
typedef struct {
    uint32_t laser_s;   // laser świeci (ruch z mocą S > 0)
    uint32_t head_s;    // głowica zasilona (przekaźnik / spindle enable)
    uint32_t job_s;     // czas pracy zadań z karty SD (bez pauz)
    uint32_t jobs;      // ukończone zadania
} stats_t;

void stats_init(void);
void stats_get(stats_t *out);
void stats_reset(void);
