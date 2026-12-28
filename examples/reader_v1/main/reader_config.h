/**
 * @file reader_config.h
 * @brief Persistent NVS settings, multi-book reading progress, and RTC fast-resume state.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <epdiy.h>
#include <esp_err.h>

#include "reader_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define READER_VCOM_MIN_MV 1000
#define READER_VCOM_MAX_MV 2500

typedef struct {
    uint16_t vcom_mv;            // Absolute VCOM in mV (1000..2500, default 1600)
    uint16_t font_size;          // Preferred RBF1 font height: 24/28/32/36/40/48
    uint16_t line_spacing_pct;   // Line spacing percentage: 120..180 (default 145)
    uint16_t margin_px;          // Page horizontal/vertical margin in px (default 40)
    uint8_t full_refresh_every;  // Auto GC16 clear after N partial updates (1..20)
    uint8_t auto_sleep_min;      // Auto deep sleep timeout in minutes (0 = disabled)
    uint8_t led_feedback;        // 1 = pulse LED2 (GPIO46) during refresh, 0 = dark mode
    uint8_t rotation;            // EPD_ROT_PORTRAIT or EPD_ROT_INVERTED_PORTRAIT
    uint8_t indent_para;         // 1 = indent paragraphs by 2 em spaces
    uint8_t sd_highspeed;        // 1 = try 40MHz SDMMC (4-layer), 0 = 20MHz (2-layer)
    uint8_t shelf_grid_mode;     // 1 = 3x3 Cover Grid bookshelf, 0 = 12-row Compact List
} reader_settings_t;

typedef struct {
    uint64_t path_hash;
    uint32_t byte_offset;
    uint32_t page_index;
    uint32_t total_pages;
    uint32_t last_read_seq;
} reader_book_progress_t;

typedef struct {
    bool active_reading;
    char last_book_path[READER_PATH_MAX];
    uint32_t last_offset;
    uint32_t last_page;
} reader_resume_state_t;

esp_err_t reader_config_init(void);

const reader_settings_t* reader_config_get(void);
reader_settings_t* reader_config_mut(void);
esp_err_t reader_config_save(void);

esp_err_t reader_config_save_progress(
    const char* book_path, uint32_t byte_offset, uint32_t page_index, uint32_t total_pages
);
bool reader_config_load_progress(const char* book_path, reader_book_progress_t* out_progress);

const reader_resume_state_t* reader_config_get_resume(void);
void reader_config_set_resume(
    bool active_reading, const char* book_path, uint32_t byte_offset, uint32_t page_index
);
esp_err_t reader_config_flush_resume_to_nvs(void);

/** Save / load Plan A Wi-Fi STA credentials in NVS (works even without MicroSD). */
esp_err_t reader_config_save_wifi(const char* ssid, const char* pass);
bool reader_config_load_wifi(char* ssid_out, size_t ssid_len, char* pass_out, size_t pass_len);

#ifdef __cplusplus
}
#endif
