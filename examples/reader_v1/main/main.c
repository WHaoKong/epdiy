/**
 * @file main.c
 * @brief EPDiy-Reader V1 application entry point (event-driven e-reader firmware).
 *
 * Architecture reference: doc/software_reader_v1/SOFTWARE_DESIGN.md
 * Hardware reference:     doc/hardware_reader_v1/HARDWARE_DESIGN.md (Rev 1.1)
 */

#include <driver/i2c_master.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <reader_v1_board.h>

#include "reader_config.h"
#include "reader_display.h"
#include "reader_font.h"
#include "reader_input.h"
#include "reader_ota.h"
#include "reader_power.h"
#include "reader_storage.h"
#include "reader_txt.h"
#include "reader_types.h"
#include "reader_ui.h"
#include "reader_wifi.h"

static const char* TAG = "reader_main";

void app_main(void) {
    ESP_LOGI(TAG, "=== EPDiy-Reader V1 Firmware Boot ===");

    // Confirm OTA image validity early to cancel automatic bootloader rollback
    reader_ota_confirm_running_app();

    // 1. Load persistent NVS settings, 16-book progress history, and RTC fast-resume state
    ESP_ERROR_CHECK(reader_config_init());

    // 2. Create shared 400kHz I2C bus (U3 TPS651851@0x68, U7 RTC@0x51, U2@0x20, U13@0x21)
    i2c_master_bus_handle_t i2c_bus = NULL;
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = READER_V1_I2C_PORT,
        .sda_io_num = READER_V1_I2C_SDA,
        .scl_io_num = READER_V1_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = false,  // External R4/R6 = 4.7k on PCB
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &i2c_bus));

    // 3. Initialize EPD display driver & Reader V1 board peripherals
    ESP_ERROR_CHECK(reader_disp_init(i2c_bus));
    ESP_ERROR_CHECK(reader_v1_periph_init(i2c_bus));

    // Brief visual heartbeat on software LED2 (GPIO46) if enabled
    if (reader_config_get()->led_feedback) {
        reader_v1_led_set(true);
        vTaskDelay(pdMS_TO_TICKS(100));
        reader_v1_led_set(false);
    }

    // 4. Initialize core services & PSRAM buffers
    ESP_ERROR_CHECK(reader_storage_init());
    reader_power_init();
    ESP_ERROR_CHECK(reader_font_init());
    ESP_ERROR_CHECK(reader_txt_init());

    // 5. Load preferred RBF1 Chinese font from /sdcard/.reader/fonts/ (falls back to FiraSans_20)
    reader_font_load(reader_config_get()->font_size);

    // 6. Initialize UI views (auto-resumes last book if waking from Deep Sleep)
    ESP_ERROR_CHECK(reader_ui_init());

    // 7. Create central event queue, bind Web Remote injection, & start Plan C input task
    QueueHandle_t evt_q = xQueueCreate(16, sizeof(reader_event_t));
    ESP_ERROR_CHECK(evt_q != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    reader_wifi_set_event_queue(evt_q);
    ESP_ERROR_CHECK(reader_input_start(evt_q));

    // 8. Main event loop (blocks with 1s tick for battery/SD-idle/auto-sleep polling)
    while (true) {
        reader_event_t ev;
        if (xQueueReceive(evt_q, &ev, pdMS_TO_TICKS(1000)) == pdTRUE) {
            reader_ui_handle_event(&ev);
        }
        reader_power_poll(evt_q, reader_storage_is_mounted());
    }
}
