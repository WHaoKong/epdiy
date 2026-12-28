/**
 * @file reader_font.h
 * @brief RBF1 4-bit antialiased Chinese font engine with PSRAM LRU cache & FiraSans fallback.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct __attribute__((packed)) {
    char magic[4];     // "RBF1"
    uint16_t version;  // 1
    uint8_t bpp;       // 4 (16-level grayscale) or 1
    uint8_t flags;     // reserved
    uint16_t pixel_height;
    int16_t ascent;
    int16_t descent;
    uint16_t line_height;
    uint32_t glyph_count;
    uint32_t index_offset;
    uint32_t bitmap_offset;
    uint32_t reserved;
} rbf1_header_t;

typedef struct __attribute__((packed)) {
    uint32_t codepoint;
    uint32_t data_offset;
    uint16_t data_len;
    uint8_t width;
    uint8_t height;
    int8_t x_offset;
    int8_t y_offset;
    uint8_t x_advance;
    uint8_t reserved;
} rbf1_glyph_entry_t;

typedef struct {
    int pixel_height;
    int ascent;
    int descent;
    int line_height;
    bool using_rbf;
    uint32_t glyph_count;
} reader_font_metrics_t;

esp_err_t reader_font_init(void);

/**
 * Load the best matching RBF1 font from /sdcard/.reader/fonts/ for desired_px
 * (e.g. reader_32.rbf, else nearest available .rbf). Falls back cleanly to built-in
 * FiraSans_20 when no RBF1 font file is present on MicroSD.
 */
esp_err_t reader_font_load(uint16_t desired_px);

void reader_font_get_metrics(reader_font_metrics_t* out_metrics);
const char* reader_font_active_name(void);

/**
 * Wrap a page/UI render frame with begin_frame()/end_frame().
 * If all glyphs hit the PSRAM LRU cache, SD stays powered OFF (0 IO).
 * On cache miss, a single FILE* is opened lazily and closed on end_frame().
 */
void reader_font_begin_frame(void);
void reader_font_end_frame(void);

/** Return pixel advance width of a Unicode codepoint without requiring SD bitmap IO. */
int reader_font_get_advance(uint32_t cp);

/** Measure UTF-8 string width in pixels. */
int reader_font_measure_utf8(const char* utf8);

/**
 * Draw a single Unicode codepoint at baseline (x, y_baseline).
 * fg_color / bg_color are 0x00 (black) .. 0xFF (white).
 * Returns pixel advance width.
 */
int reader_font_draw_cp(
    uint32_t cp, int x, int y_baseline, uint8_t fg_color, uint8_t bg_color, uint8_t* fb
);

/**
 * Draw a UTF-8 string on a single line clipped to max_x (adds "..." if truncated).
 * Returns final cursor x.
 */
int reader_font_draw_utf8(
    const char* utf8,
    int x,
    int y_baseline,
    int max_x,
    uint8_t fg_color,
    uint8_t bg_color,
    uint8_t* fb
);

#ifdef __cplusplus
}
#endif
