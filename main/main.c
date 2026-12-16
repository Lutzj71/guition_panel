#include "board.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "grbl_link.h"
#include "log_buf.h"
#include "nvs_flash.h"
#include "sdcard.h"
#include "settings.h"
#include "settings_backup.h"
#include "stats.h"
#include "board_update.h"
#include "ui.h"
#include "wifi_mgr.h"

static const char *TAG = "main";

// Obraz wgrany przez OTA startuje w trybie próbnym. Jeśli przez 20 s nic go nie zrestartowało
// (panic, watchdog), uznajemy go za sprawny; inaczej przy następnym starcie bootloader wraca do poprzedniego.
static void ota_confirm_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(20000));
    esp_ota_img_states_t st;
    const esp_partition_t *p = esp_ota_get_running_partition();
    if (esp_ota_get_state_partition(p, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "nowy firmware potwierdzony (%s)", p->label);
    }
    vTaskDelete(NULL);
}

void app_main(void)
{
    log_buf_init();      // kopia logów do odczytu przez Wi-Fi (GET /log) - USB-C panelu to OTG, nie konsola
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    lv_disp_t *disp = board_init();
    if (!disp) {
        ESP_LOGE(TAG, "inicjalizacja wyświetlacza nie powiodła się");
        return;
    }
    grbl_link_init();
    stats_init();
    settings_init();
    sb_init();
    bu_init();
    ui_create(disp);

    sdcard_init();       // montowanie i nadzór obecności karty w osobnym zadaniu
    wifi_mgr_init();     // w osobnym zadaniu - nie blokuje interfejsu, gdy C6 nie odpowiada
    xTaskCreate(ota_confirm_task, "ota_ok", 3072, NULL, 2, NULL);
}
