/**
 * @file reader_cover.h
 * @brief Book cover extractor & 4bpp RCOV thumbnail cache (/sdcard/.reader/covers/<hash>.cov).
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "reader_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define READER_COVER_W 240
#define READER_COVER_H 320
#define READER_COVER_4BPP_BYTES (((READER_COVER_W + 1) / 2) * READER_COVER_H)

typedef struct __attribute__((packed)) {
    char magic[4];      // "RCOV"
    uint16_t version;   // 1
    uint16_t width;     // 240
    uint16_t height;    // 320
    uint16_t flags;     // bit0: 1 = has 4bpp pixel payload, 0 = cached negative (no cover)
    uint32_t src_size;  // Source book file_size for cache invalidation
} rcov_header_t;

/**
 * Load or build a 240x320 4-bit dithered cover for book into out_4bpp (READER_COVER_4BPP_BYTES).
 * Returns true if a real cover image was loaded/built, false if the book has no cover
 * (caller should render a clean typographic fallback cover).
 */
bool reader_cover_get(const reader_book_info_t* book, uint8_t* out_4bpp);

#ifdef __cplusplus
}
#endif
