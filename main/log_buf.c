#include "log_buf.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

// Bufor cykliczny logów w PSRAM. Złącze USB-C panelu prowadzi do USB OTG (port COM jest tylko w trybie
// BOOT, z ROM), więc w normalnej pracy logi czyta się przez Wi-Fi: GET /log.

#define LOG_BUF_SIZE (32 * 1024)

static char *s_buf;
static size_t s_head;          // następna pozycja zapisu
static bool s_wrapped;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_prev;

static int log_vprintf(const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    char line[256];
    int n = vsnprintf(line, sizeof line, fmt, ap2);
    va_end(ap2);
    if (n > (int)sizeof line - 1) n = sizeof line - 1;
    if (n > 0 && s_buf) {
        portENTER_CRITICAL(&s_mux);
        for (int i = 0; i < n; i++) {
            s_buf[s_head++] = line[i];
            if (s_head == LOG_BUF_SIZE) { s_head = 0; s_wrapped = true; }
        }
        portEXIT_CRITICAL(&s_mux);
    }
    return s_prev ? s_prev(fmt, ap) : n;
}

void log_buf_init(void)
{
    s_buf = heap_caps_malloc(LOG_BUF_SIZE, MALLOC_CAP_SPIRAM);
    if (s_buf) s_prev = esp_log_set_vprintf(log_vprintf);
}

size_t log_buf_copy(char *out, size_t max)
{
    if (!s_buf || !max) return 0;
    size_t n = 0;
    portENTER_CRITICAL(&s_mux);
    size_t start = s_wrapped ? s_head : 0;
    size_t len = s_wrapped ? LOG_BUF_SIZE : s_head;
    if (len > max) { start = (start + (len - max)) % LOG_BUF_SIZE; len = max; }
    for (; n < len; n++) out[n] = s_buf[(start + n) % LOG_BUF_SIZE];
    portEXIT_CRITICAL(&s_mux);
    return n;
}

size_t log_buf_size(void) { return LOG_BUF_SIZE; }
