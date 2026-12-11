#pragma once

#include <stddef.h>

// Kopia logów ESP_LOG w buforze cyklicznym (32 KB, PSRAM), do odczytu przez HTTP (GET /log).
void log_buf_init(void);                    // jak najwcześniej w app_main
size_t log_buf_copy(char *out, size_t max); // najnowsze max bajtów, od najstarszego
size_t log_buf_size(void);
