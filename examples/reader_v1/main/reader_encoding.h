/**
 * @file reader_encoding.h
 * @brief Text encoding detection & streaming Unicode decoder (UTF-8, UTF-16 LE/BE, GBK).
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RENC_UTF8 = 0,
    RENC_GBK = 1,
    RENC_UTF16LE = 2,
    RENC_UTF16BE = 3,
} reader_encoding_t;

/** Detect encoding from the first bytes of a text file and report BOM length to skip. */
reader_encoding_t reader_encoding_detect(const uint8_t* sample, size_t len, size_t* out_bom_len);

/** Lazily load /sdcard/.reader/gbk2uni.bin (48 KB) into PSRAM if not already loaded. */
bool reader_encoding_ensure_gbk_table(void);

/**
 * Decode one Unicode codepoint (UCS-4) from buf[0..len-1].
 * Always consumes >= 1 byte when len > 0 so callers never stall on malformed bytes.
 */
size_t reader_encoding_next_cp(
    reader_encoding_t enc, const uint8_t* buf, size_t len, uint32_t* out_cp
);

const char* reader_encoding_name(reader_encoding_t enc);

#ifdef __cplusplus
}
#endif
