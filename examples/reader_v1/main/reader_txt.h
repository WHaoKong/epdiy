/**
 * @file reader_txt.h
 * @brief Sliding-window PSRAM TXT reader with CJK Kinsoku typesetting, .idx pagination cache, and
 * TOC.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <epdiy.h>
#include <esp_err.h>

#include "reader_encoding.h"
#include "reader_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define READER_MAX_TOC_ENTRIES 192
#define READER_TOC_TITLE_MAX 64

typedef struct {
    uint32_t byte_offset;
    char title[READER_TOC_TITLE_MAX];
} reader_toc_entry_t;

esp_err_t reader_txt_init(void);

/**
 * Open a TXT book at a target byte offset (0 for start, or saved progress offset).
 * Loads/validates /sdcard/.reader/idx/<hash>.idx and extracts chapter TOC entries.
 */
esp_err_t reader_txt_open(const char* path, uint32_t resume_offset, EpdRect body_rect);

/**
 * Extended open supporting cached streams (e.g., EPUB -> .utxt):
 * reads text from stream_path while saving progress/resume under logical_book_path
 * and displaying display_title in the UI header.
 */
esp_err_t reader_txt_open_ex(
    const char* stream_path,
    const char* logical_book_path,
    const char* display_title,
    uint32_t resume_offset,
    EpdRect body_rect
);

/** Flush .idx cache & reading progress, then release active book state. */
void reader_txt_close(void);

bool reader_txt_is_open(void);
const char* reader_txt_book_path(void);
const char* reader_txt_book_name(void);
reader_encoding_t reader_txt_encoding(void);
uint32_t reader_txt_file_size(void);
uint32_t reader_txt_current_offset(void);
uint32_t reader_txt_current_page(void);
uint32_t reader_txt_indexed_pages(void);
bool reader_txt_index_complete(void);
int reader_txt_progress_percent(void);

/** Re-layout pagination from current byte offset after font size / margin / spacing changes. */
esp_err_t reader_txt_relayout(EpdRect body_rect);

/** Page navigation (returns true if page changed). */
bool reader_txt_next_page(EpdRect body_rect);
bool reader_txt_prev_page(EpdRect body_rect);
bool reader_txt_goto_offset(uint32_t target_offset, EpdRect body_rect);

/** Chapter navigation using extracted TOC entries. */
int reader_txt_toc_count(void);
const reader_toc_entry_t* reader_txt_toc_get(int idx);
int reader_txt_current_toc_index(void);
bool reader_txt_next_chapter(EpdRect body_rect);
bool reader_txt_prev_chapter(EpdRect body_rect);

/** Render current page into framebuffer using active reader_font. */
void reader_txt_render_page(EpdRect body_rect, uint8_t* fb);

/** Persist current .idx pagination cache to MicroSD and current progress to NVS. */
void reader_txt_save_state(void);

#ifdef __cplusplus
}
#endif
