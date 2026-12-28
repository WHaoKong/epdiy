/**
 * @file reader_epub.h
 * @brief EPUB parser that extracts ordered XHTML spine chapters into a cached UTF-8 stream
 *        consumed directly by reader_txt (reusing CJK typesetting, .idx cache, TOC, and resume).
 */

#pragma once

#include <stddef.h>

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Ensure /sdcard/.reader/idx/<hash>.utxt is up to date for epub_path.
 * On cache hit (matching EPUB file size), returns in <5ms with zero decompression.
 * On first open, parses container.xml -> content.opf (manifest + spine) and streams
 * cleaned UTF-8 chapters to out_utxt_path.
 */
esp_err_t reader_epub_prepare_cache(
    const char* epub_path,
    char* out_utxt_path,
    size_t out_utxt_len,
    char* out_title,
    size_t out_title_len
);

/**
 * Extract the cover image (JPEG/PNG) from an EPUB into a newly allocated PSRAM buffer.
 * Supports EPUB 3 (properties="cover-image"), EPUB 2 (<meta name="cover">), and filename fallback.
 * Caller must free *out_img with heap_caps_free().
 */
esp_err_t reader_epub_extract_cover(const char* epub_path, uint8_t** out_img, size_t* out_img_len);

#ifdef __cplusplus
}
#endif
