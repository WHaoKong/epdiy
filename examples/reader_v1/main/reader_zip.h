/**
 * @file reader_zip.h
 * @brief Minimal PSRAM ZIP archive reader (STORE + ROM tinfl DEFLATE) for EPUB/CBZ.
 *
 * Strictly obeys the Reader V1 storage contract: never holds an open FILE* across calls.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_err.h>

#include "reader_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define READER_ZIP_NAME_MAX 128
#define READER_ZIP_MAX_ENTRIES 1024

typedef struct {
    char name[READER_ZIP_NAME_MAX];
    uint16_t comp_method;  // 0 = STORE, 8 = DEFLATE
    uint32_t comp_size;
    uint32_t uncomp_size;
    uint32_t local_hdr_offset;
} reader_zip_entry_t;

typedef struct {
    char path[READER_PATH_MAX];
    reader_zip_entry_t* entries;
    uint32_t entry_count;
} reader_zip_t;

esp_err_t reader_zip_open(const char* path, reader_zip_t* out_zip);
void reader_zip_close(reader_zip_t* zip);

const reader_zip_entry_t* reader_zip_find(const reader_zip_t* zip, const char* entry_path);

/**
 * Extract a single entry into a newly allocated PSRAM buffer (null-terminated).
 * Caller must free *out_buf with heap_caps_free().
 */
esp_err_t reader_zip_extract(
    const reader_zip_t* zip, const reader_zip_entry_t* entry, uint8_t** out_buf, size_t* out_len
);

#ifdef __cplusplus
}
#endif
