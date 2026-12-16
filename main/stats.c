#include "stats.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gcode_stream.h"
#include "grbl_link.h"
#include "nvs.h"

static stats_t s_st, s_saved;

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open("gp_stat", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "cnt", &s_st, sizeof s_st);
    nvs_commit(h);
    nvs_close(h);
    s_saved = s_st;
}

static void task(void *arg)
{
    gs_state_t prev = GS_IDLE;
    int since_save = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        grbl_status_t st;
        grbl_link_get_status(&st);
        gs_status_t gs;
        gcode_stream_get(&gs);
        if (!st.stale) {
            if (st.laser_on) s_st.head_s++;
            if (st.laser_on && st.state_id == GRBL_ST_RUN && st.spindle > 0.5f) s_st.laser_s++;
        }
        if (gs.state == GS_RUNNING) s_st.job_s++;
        bool done = gs.state == GS_DONE && prev != GS_DONE;
        if (done) s_st.jobs++;
        prev = gs.state;
        // zapis co 2 minuty przy zmianie (rzadko, żeby nie zużywać flasha) i po zakończeniu zadania
        if (++since_save >= 120 || done) {
            since_save = 0;
            if (memcmp(&s_st, &s_saved, sizeof s_st)) save();
        }
    }
}

void stats_init(void)
{
    nvs_handle_t h;
    if (nvs_open("gp_stat", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof s_st;
        if (nvs_get_blob(h, "cnt", &s_st, &n) != ESP_OK || n != sizeof s_st) memset(&s_st, 0, sizeof s_st);
        nvs_close(h);
    }
    s_saved = s_st;
    xTaskCreate(task, "stats", 3072, NULL, 2, NULL);
}

void stats_get(stats_t *out) { *out = s_st; }

void stats_reset(void)
{
    memset(&s_st, 0, sizeof s_st);
    save();
}
