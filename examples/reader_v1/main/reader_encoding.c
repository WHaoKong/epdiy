/**
 * @file reader_encoding.c
 * @brief UTF-8, UTF-16 LE/BE, and table-backed GBK->Unicode streaming decoder.
 */

#include "reader_encoding.h"

#include <stdio.h>

#include <esp_heap_caps.h>
#include <esp_log.h>

#include "reader_storage.h"
#include "reader_types.h"

static const char* TAG = "reader_enc";

// GBK mapping table: lead 0x81..0xFE (126) x trail 0x40..0xFE (191) -> uint16_t UCS-2
#define GBK_LEAD_MIN 0x81u
#define GBK_LEAD_MAX 0xFEu
#define GBK_TRAIL_MIN 0x40u
#define GBK_TRAIL_MAX 0xFEu
#define GBK_TRAIL_SPAN 191u
#define GBK_TABLE_ENTS (126u * GBK_TRAIL_SPAN)
#define GBK_TABLE_SIZE (GBK_TABLE_ENTS * sizeof(uint16_t))

static uint16_t* g_gbk_table = NULL;
static bool g_gbk_load_attempted = false;

static bool is_valid_utf8_sample(const uint8_t* s, size_t len) {
    size_t i = 0;
    int multibyte_ok = 0;
    while (i < len) {
        uint8_t c = s[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= len) {
                break;  // Truncated at sample boundary
            }
            if ((s[i + 1] & 0xC0) != 0x80 || c < 0xC2) {
                return false;
            }
            i += 2;
            multibyte_ok++;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= len) {
                break;
            }
            if ((s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80) {
                return false;
            }
            i += 3;
            multibyte_ok++;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= len) {
                break;
            }
            if ((s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80
                || (s[i + 3] & 0xC0) != 0x80) {
                return false;
            }
            i += 4;
            multibyte_ok++;
        } else {
            return false;
        }
    }
    (void)multibyte_ok;
    return true;
}

reader_encoding_t reader_encoding_detect(const uint8_t* sample, size_t len, size_t* out_bom_len) {
    if (out_bom_len != NULL) {
        *out_bom_len = 0;
    }
    if (sample == NULL || len == 0) {
        return RENC_UTF8;
    }
    if (len >= 3 && sample[0] == 0xEF && sample[1] == 0xBB && sample[2] == 0xBF) {
        if (out_bom_len != NULL) {
            *out_bom_len = 3;
        }
        return RENC_UTF8;
    }
    if (len >= 2 && sample[0] == 0xFF && sample[1] == 0xFE) {
        if (out_bom_len != NULL) {
            *out_bom_len = 2;
        }
        return RENC_UTF16LE;
    }
    if (len >= 2 && sample[0] == 0xFE && sample[1] == 0xFF) {
        if (out_bom_len != NULL) {
            *out_bom_len = 2;
        }
        return RENC_UTF16BE;
    }
    size_t check_len = len > 4096 ? 4096 : len;
    if (is_valid_utf8_sample(sample, check_len)) {
        return RENC_UTF8;
    }
    return RENC_GBK;
}

bool reader_encoding_ensure_gbk_table(void) {
    if (g_gbk_table != NULL) {
        return true;
    }
    if (g_gbk_load_attempted) {
        return false;
    }
    g_gbk_load_attempted = true;

    if (reader_storage_acquire() != ESP_OK) {
        return false;
    }

    FILE* fp = fopen(READER_GBK_TABLE_PATH, "rb");
    if (fp != NULL) {
        uint16_t* tbl
            = (uint16_t*)heap_caps_malloc(GBK_TABLE_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (tbl != NULL) {
            if (fread(tbl, 1, GBK_TABLE_SIZE, fp) == GBK_TABLE_SIZE) {
                g_gbk_table = tbl;
                ESP_LOGI(
                    TAG, "Loaded GBK->Unicode table (%u bytes) into PSRAM", (unsigned)GBK_TABLE_SIZE
                );
            } else {
                heap_caps_free(tbl);
                ESP_LOGW(TAG, "gbk2uni.bin truncated");
            }
        }
        fclose(fp);
    } else {
        ESP_LOGW(
            TAG, "Optional %s not found; GBK CJK will display fallback boxes", READER_GBK_TABLE_PATH
        );
    }

    reader_storage_release();
    return g_gbk_table != NULL;
}

size_t reader_encoding_next_cp(
    reader_encoding_t enc, const uint8_t* buf, size_t len, uint32_t* out_cp
) {
    if (buf == NULL || len == 0) {
        if (out_cp != NULL) {
            *out_cp = 0;
        }
        return 0;
    }

    uint32_t cp = 0xFFFDu;
    size_t used = 1;

    if (enc == RENC_UTF8) {
        uint8_t c0 = buf[0];
        if (c0 < 0x80) {
            cp = c0;
            used = 1;
        } else if ((c0 & 0xE0) == 0xC0 && len >= 2 && (buf[1] & 0xC0) == 0x80) {
            cp = ((uint32_t)(c0 & 0x1F) << 6) | (uint32_t)(buf[1] & 0x3F);
            used = 2;
        } else if (
            (c0 & 0xF0) == 0xE0 && len >= 3 && (buf[1] & 0xC0) == 0x80 && (buf[2] & 0xC0) == 0x80
        ) {
            cp = ((uint32_t)(c0 & 0x0F) << 12) | ((uint32_t)(buf[1] & 0x3F) << 6)
                 | (uint32_t)(buf[2] & 0x3F);
            used = 3;
        } else if (
            (c0 & 0xF8) == 0xF0 && len >= 4 && (buf[1] & 0xC0) == 0x80 && (buf[2] & 0xC0) == 0x80
            && (buf[3] & 0xC0) == 0x80
        ) {
            cp = ((uint32_t)(c0 & 0x07) << 18) | ((uint32_t)(buf[1] & 0x3F) << 12)
                 | ((uint32_t)(buf[2] & 0x3F) << 6) | (uint32_t)(buf[3] & 0x3F);
            used = 4;
        }
    } else if (enc == RENC_UTF16LE || enc == RENC_UTF16BE) {
        if (len >= 2) {
            uint16_t u1 = (enc == RENC_UTF16LE) ? (uint16_t)(buf[0] | ((uint16_t)buf[1] << 8))
                                                : (uint16_t)(((uint16_t)buf[0] << 8) | buf[1]);
            used = 2;
            if (u1 >= 0xD800 && u1 <= 0xDBFF && len >= 4) {
                uint16_t u2 = (enc == RENC_UTF16LE) ? (uint16_t)(buf[2] | ((uint16_t)buf[3] << 8))
                                                    : (uint16_t)(((uint16_t)buf[2] << 8) | buf[3]);
                if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                    cp = 0x10000u + (((uint32_t)(u1 - 0xD800) << 10) | (uint32_t)(u2 - 0xDC00));
                    used = 4;
                }
            } else {
                cp = u1;
            }
        }
    } else {
        // RENC_GBK
        uint8_t c0 = buf[0];
        if (c0 < 0x80) {
            cp = c0;
            used = 1;
        } else if (
            c0 >= GBK_LEAD_MIN && c0 <= GBK_LEAD_MAX && len >= 2 && buf[1] >= GBK_TRAIL_MIN
            && buf[1] <= GBK_TRAIL_MAX && buf[1] != 0x7F
        ) {
            used = 2;
            if (g_gbk_table != NULL) {
                uint32_t idx = (uint32_t)(c0 - GBK_LEAD_MIN) * GBK_TRAIL_SPAN
                               + (uint32_t)(buf[1] - GBK_TRAIL_MIN);
                uint16_t mapped = g_gbk_table[idx];
                cp = (mapped != 0) ? mapped : 0xFFFDu;
            }
        }
    }

    if (out_cp != NULL) {
        *out_cp = cp;
    }
    return used;
}

const char* reader_encoding_name(reader_encoding_t enc) {
    switch (enc) {
        case RENC_UTF8:
            return "UTF-8";
        case RENC_GBK:
            return "GBK";
        case RENC_UTF16LE:
            return "UTF-16LE";
        case RENC_UTF16BE:
            return "UTF-16BE";
        default:
            return "Unknown";
    }
}
