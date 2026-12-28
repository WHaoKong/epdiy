/**
 * @file reader_display.h
 * @brief EPDiy display lifecycle, automatic ghosting-clear refresh manager, and UI primitives.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <driver/i2c_master.h>
#include <epdiy.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

// Select your 34-pin 6.0" 300 PPI panel: ED060KC1 or ED060KD1
#define READER_V1_DISPLAY ED060KC1

esp_err_t reader_disp_init(i2c_master_bus_handle_t shared_i2c_bus);

/** Apply current VCOM and rotation from reader_config_get(). */
void reader_disp_apply_settings(void);

uint8_t* reader_disp_fb(void);
int reader_disp_width(void);
int reader_disp_height(void);
int reader_disp_last_temp_c(void);
int reader_disp_partial_count(void);

/** Fill front framebuffer white (0xFF). */
void reader_disp_clear_fb(void);

/**
 * Flush full screen to the EPD.
 * Automatically promotes to epd_clear() + MODE_GC16 when force_full is true or
 * when partial updates reach cfg->full_refresh_every.
 */
void reader_disp_flush(bool force_full);

/** Fast partial update of a rectangular region (e.g. popup menu or status bar). */
void reader_disp_flush_area(EpdRect area, enum EpdDrawMode mode);

/** Drawing helpers (coordinates are in rotated display space). */
void reader_disp_draw_thick_rect(EpdRect rect, int thickness, uint8_t color);
void reader_disp_draw_battery(int x, int y, int w, int h, int pct, bool charging);
void reader_disp_draw_progress_bar(int x, int y, int w, int h, int pct);

#ifdef __cplusplus
}
#endif
