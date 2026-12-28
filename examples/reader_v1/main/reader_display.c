/**
 * @file reader_display.c
 * @brief Display driver wrapper with automatic GC16 ghosting clearance and LED2 status control.
 */

#include "reader_display.h"

#include <string.h>

#include <esp_log.h>
#include <reader_v1_board.h>

#include "reader_config.h"

static const char* TAG = "reader_disp";

static EpdiyHighlevelState g_hl;
static bool g_initialized = false;
static int g_partial_count = 0;
static int g_last_temp_c = 25;

esp_err_t reader_disp_init(i2c_master_bus_handle_t shared_i2c_bus) {
    EpdI2cConfig epd_i2c = { .bus_handle = shared_i2c_bus };
    EpdInitConfig epd_cfg = { .i2c = shared_i2c_bus ? &epd_i2c : NULL };
    epd_init_with_config(&epd_board_reader_v1, &READER_V1_DISPLAY, EPD_LUT_64K, &epd_cfg);

    g_hl = epd_hl_init(EPD_BUILTIN_WAVEFORM);
    g_initialized = true;
    g_partial_count = 0;

    reader_disp_apply_settings();
    ESP_LOGI(
        TAG,
        "Display ready: %dx%d (rotated), VCOM=%dmV",
        epd_rotated_display_width(),
        epd_rotated_display_height(),
        reader_config_get()->vcom_mv
    );
    return ESP_OK;
}

void reader_disp_apply_settings(void) {
    if (!g_initialized) {
        return;
    }
    const reader_settings_t* cfg = reader_config_get();
    epd_set_vcom(cfg->vcom_mv);
    epd_set_rotation((enum EpdRotation)cfg->rotation);
}

uint8_t* reader_disp_fb(void) {
    return epd_hl_get_framebuffer(&g_hl);
}

int reader_disp_width(void) {
    return epd_rotated_display_width();
}

int reader_disp_height(void) {
    return epd_rotated_display_height();
}

int reader_disp_last_temp_c(void) {
    return g_last_temp_c;
}

int reader_disp_partial_count(void) {
    return g_partial_count;
}

void reader_disp_clear_fb(void) {
    if (g_initialized) {
        epd_hl_set_all_white(&g_hl);
    }
}

void reader_disp_flush(bool force_full) {
    if (!g_initialized) {
        return;
    }
    const reader_settings_t* cfg = reader_config_get();
    if (cfg->led_feedback) {
        reader_v1_led_set(true);
    }

    epd_poweron();
    g_last_temp_c = (int)epd_ambient_temperature();

    bool do_full = force_full || (g_partial_count >= (int)cfg->full_refresh_every);
    if (do_full) {
        epd_clear();
        // Sync back_fb with the physically cleared white display before GC16 draw
        size_t fb_bytes = (size_t)(epd_width() / 2) * (size_t)epd_height();
        memset(g_hl.back_fb, 0xFF, fb_bytes);
        epd_hl_update_screen(&g_hl, MODE_GC16, g_last_temp_c);
        g_partial_count = 0;
    } else {
        epd_hl_update_screen(&g_hl, MODE_GL16, g_last_temp_c);
        g_partial_count++;
    }

    epd_poweroff();
    if (cfg->led_feedback) {
        reader_v1_led_set(false);
    }
}

void reader_disp_flush_area(EpdRect area, enum EpdDrawMode mode) {
    if (!g_initialized) {
        return;
    }
    const reader_settings_t* cfg = reader_config_get();
    if (cfg->led_feedback) {
        reader_v1_led_set(true);
    }

    epd_poweron();
    g_last_temp_c = (int)epd_ambient_temperature();
    epd_hl_update_area(&g_hl, mode, g_last_temp_c, area);
    g_partial_count++;
    epd_poweroff();

    if (cfg->led_feedback) {
        reader_v1_led_set(false);
    }
}

void reader_disp_draw_thick_rect(EpdRect rect, int thickness, uint8_t color) {
    uint8_t* fb = reader_disp_fb();
    for (int i = 0; i < thickness; i++) {
        EpdRect r = {
            .x = rect.x + i,
            .y = rect.y + i,
            .width = rect.width - 2 * i,
            .height = rect.height - 2 * i,
        };
        if (r.width <= 0 || r.height <= 0) {
            break;
        }
        epd_draw_rect(r, color, fb);
    }
}

void reader_disp_draw_battery(int x, int y, int w, int h, int pct, bool charging) {
    uint8_t* fb = reader_disp_fb();
    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }

    EpdRect body = { .x = x, .y = y, .width = w - 4, .height = h };
    reader_disp_draw_thick_rect(body, 2, 0x00);

    // Positive battery terminal nub
    EpdRect nub = { .x = x + w - 4, .y = y + h / 4, .width = 4, .height = h / 2 };
    epd_fill_rect(nub, 0x00, fb);

    int inner_w = body.width - 6;
    int fill_w = (inner_w * pct) / 100;
    if (fill_w > 0) {
        EpdRect fill = {
            .x = x + 3,
            .y = y + 3,
            .width = fill_w,
            .height = h - 6,
        };
        epd_fill_rect(fill, charging ? 0x55 : 0x00, fb);
    }
}

void reader_disp_draw_progress_bar(int x, int y, int w, int h, int pct) {
    uint8_t* fb = reader_disp_fb();
    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }
    EpdRect frame = { .x = x, .y = y, .width = w, .height = h };
    epd_fill_rect(frame, 0xFF, fb);
    epd_draw_rect(frame, 0x00, fb);

    int fill_w = ((w - 4) * pct) / 100;
    if (fill_w > 0) {
        EpdRect bar = { .x = x + 2, .y = y + 2, .width = fill_w, .height = h - 4 };
        epd_fill_rect(bar, 0x22, fb);
    }
}
