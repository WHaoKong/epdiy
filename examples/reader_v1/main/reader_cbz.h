/**
 * @file reader_cbz.h
 * @brief Natural-sorted CBZ comic archive & standalone JPEG/PNG/BMP image viewer.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <epdiy.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Open a .cbz archive or standalone .jpg/.png/.bmp image at resume_page (0-based). */
esp_err_t reader_cbz_open(const char* path, uint32_t resume_page);
void reader_cbz_close(void);

bool reader_cbz_is_open(void);
const char* reader_cbz_book_path(void);
const char* reader_cbz_book_name(void);
uint32_t reader_cbz_current_page(void);
uint32_t reader_cbz_total_pages(void);
int reader_cbz_progress_percent(void);

bool reader_cbz_next_page(int step);
bool reader_cbz_prev_page(int step);

/** Decode, aspect-fit, Floyd-Steinberg dither, and blit current page onto fb. */
esp_err_t reader_cbz_render_page(EpdRect body_rect, uint8_t* fb);

/** Persist current comic page index to NVS & RTC fast-resume state. */
void reader_cbz_save_state(void);

/**
 * Extract the natural-sorted first image from a .cbz archive (used by reader_cover).
 * Caller must free *out_img with heap_caps_free().
 */
esp_err_t reader_cbz_extract_first_image(
    const char* cbz_path, uint8_t** out_img, size_t* out_img_len
);

#ifdef __cplusplus
}
#endif
