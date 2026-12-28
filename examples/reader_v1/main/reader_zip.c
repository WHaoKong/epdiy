/**
 * @file reader_zip.c
 * @brief Lightweight ZIP Central Directory parser + ESP32-S3 ROM tinfl DEFLATE extractor.
 */

#include "reader_zip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include <esp_heap_caps.h>
#include <esp_log.h>

#ifndef READER_ZIP_USE_HOST_INFLATE
#include <miniz.h>
#else
// Host unit-test hook provided by test harness
extern size_t reader_zip_host_inflate(
    void* out_buf, size_t out_len, const void* src_buf, size_t src_len
);
#endif

#include "reader_storage.h"

static const char* TAG = "reader_zip";

#define ZIP_SIG_LOCAL 0x04034B50u
#define ZIP_SIG_CD 0x02014B50u
#define ZIP_SIG_EOCD 0x06054B50u

#define ZIP_MAX_EXTRACT_BYTES (2u * 1024u * 1024u)  // Guard against corrupt 50MB entries

static uint16_t rd_u16(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_u32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static const char* strip_leading_slash(const char* p) {
    while (*p == '/' || *p == '\\') {
        p++;
    }
    if (p[0] == '.' && (p[1] == '/' || p[1] == '\\')) {
        p += 2;
    }
    return p;
}

esp_err_t reader_zip_open(const char* path, reader_zip_t* out_zip) {
    if (path == NULL || out_zip == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_zip, 0, sizeof(*out_zip));

    if (reader_storage_acquire() != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }

    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 22) {
        reader_storage_release();
        return ESP_ERR_INVALID_SIZE;
    }
    uint32_t file_size = (uint32_t)st.st_size;

    FILE* fp = fopen(path, "rb");
    if (fp == NULL) {
        reader_storage_release();
        return ESP_ERR_NOT_FOUND;
    }

    // 1. Locate End-Of-Central-Directory (EOCD) in the last <= 65557 bytes
    uint32_t tail_len = file_size < 65557u ? file_size : 65557u;
    uint8_t* tail = (uint8_t*)heap_caps_malloc(tail_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (tail == NULL) {
        fclose(fp);
        reader_storage_release();
        return ESP_ERR_NO_MEM;
    }

    if (fseek(fp, (long)(file_size - tail_len), SEEK_SET) != 0
        || fread(tail, 1, tail_len, fp) != tail_len) {
        heap_caps_free(tail);
        fclose(fp);
        reader_storage_release();
        return ESP_FAIL;
    }

    int32_t eocd_pos = -1;
    for (int32_t i = (int32_t)tail_len - 22; i >= 0; i--) {
        if (rd_u32(tail + i) == ZIP_SIG_EOCD) {
            uint16_t comment_len = rd_u16(tail + i + 20);
            if ((uint32_t)i + 22u + (uint32_t)comment_len == tail_len) {
                eocd_pos = i;
                break;
            }
        }
    }

    if (eocd_pos < 0) {
        heap_caps_free(tail);
        fclose(fp);
        reader_storage_release();
        ESP_LOGE(TAG, "ZIP EOCD not found in %s", path);
        return ESP_ERR_INVALID_ARG;
    }

    uint16_t total_entries = rd_u16(tail + eocd_pos + 10);
    uint32_t cd_size = rd_u32(tail + eocd_pos + 12);
    uint32_t cd_offset = rd_u32(tail + eocd_pos + 16);
    heap_caps_free(tail);

    if (cd_offset + cd_size > file_size || cd_size == 0 || cd_size > 1024u * 1024u) {
        fclose(fp);
        reader_storage_release();
        return ESP_ERR_INVALID_SIZE;
    }

    // 2. Read Central Directory into PSRAM and parse entries
    uint8_t* cd = (uint8_t*)heap_caps_malloc(cd_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (cd == NULL) {
        fclose(fp);
        reader_storage_release();
        return ESP_ERR_NO_MEM;
    }
    if (fseek(fp, (long)cd_offset, SEEK_SET) != 0 || fread(cd, 1, cd_size, fp) != cd_size) {
        heap_caps_free(cd);
        fclose(fp);
        reader_storage_release();
        return ESP_FAIL;
    }
    fclose(fp);
    reader_storage_release();

    uint32_t cap = total_entries < READER_ZIP_MAX_ENTRIES ? total_entries : READER_ZIP_MAX_ENTRIES;
    reader_zip_entry_t* entries = (reader_zip_entry_t*)heap_caps_calloc(
        cap > 0 ? cap : 1, sizeof(reader_zip_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (entries == NULL) {
        heap_caps_free(cd);
        return ESP_ERR_NO_MEM;
    }

    uint32_t off = 0;
    uint32_t parsed = 0;
    while (off + 46u <= cd_size && parsed < cap) {
        if (rd_u32(cd + off) != ZIP_SIG_CD) {
            break;
        }
        uint16_t method = rd_u16(cd + off + 10);
        uint32_t comp_sz = rd_u32(cd + off + 20);
        uint32_t uncomp_sz = rd_u32(cd + off + 24);
        uint16_t name_len = rd_u16(cd + off + 28);
        uint16_t extra_len = rd_u16(cd + off + 30);
        uint16_t cmt_len = rd_u16(cd + off + 32);
        uint32_t lhdr_off = rd_u32(cd + off + 42);

        if (off + 46u + name_len + extra_len + cmt_len > cd_size) {
            break;
        }

        reader_zip_entry_t* e = &entries[parsed++];
        size_t copy_n = name_len < (READER_ZIP_NAME_MAX - 1) ? name_len : (READER_ZIP_NAME_MAX - 1);
        memcpy(e->name, cd + off + 46u, copy_n);
        e->name[copy_n] = '\0';
        // Normalize backslashes to forward slashes
        for (size_t k = 0; k < copy_n; k++) {
            if (e->name[k] == '\\') {
                e->name[k] = '/';
            }
        }
        e->comp_method = method;
        e->comp_size = comp_sz;
        e->uncomp_size = uncomp_sz;
        e->local_hdr_offset = lhdr_off;

        off += 46u + name_len + extra_len + cmt_len;
    }

    heap_caps_free(cd);

    snprintf(out_zip->path, sizeof(out_zip->path), "%s", path);
    out_zip->entries = entries;
    out_zip->entry_count = parsed;
    ESP_LOGI(TAG, "Opened ZIP %s (%lu entries)", path, (unsigned long)parsed);
    return ESP_OK;
}

void reader_zip_close(reader_zip_t* zip) {
    if (zip == NULL) {
        return;
    }
    if (zip->entries != NULL) {
        heap_caps_free(zip->entries);
    }
    memset(zip, 0, sizeof(*zip));
}

const reader_zip_entry_t* reader_zip_find(const reader_zip_t* zip, const char* entry_path) {
    if (zip == NULL || zip->entries == NULL || entry_path == NULL) {
        return NULL;
    }
    const char* target = strip_leading_slash(entry_path);
    for (uint32_t i = 0; i < zip->entry_count; i++) {
        if (strcasecmp(strip_leading_slash(zip->entries[i].name), target) == 0) {
            return &zip->entries[i];
        }
    }
    return NULL;
}

esp_err_t reader_zip_extract(
    const reader_zip_t* zip, const reader_zip_entry_t* entry, uint8_t** out_buf, size_t* out_len
) {
    if (zip == NULL || entry == NULL || out_buf == NULL || out_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_buf = NULL;
    *out_len = 0;

    if (entry->comp_method != 0 && entry->comp_method != 8) {
        ESP_LOGW(TAG, "Unsupported ZIP method %u for %s", entry->comp_method, entry->name);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (entry->uncomp_size > ZIP_MAX_EXTRACT_BYTES) {
        ESP_LOGW(
            TAG,
            "ZIP entry too large (%lu bytes): %s",
            (unsigned long)entry->uncomp_size,
            entry->name
        );
        return ESP_ERR_NO_MEM;
    }

    if (reader_storage_acquire() != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    FILE* fp = fopen(zip->path, "rb");
    if (fp == NULL) {
        reader_storage_release();
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t lhdr[30];
    if (fseek(fp, (long)entry->local_hdr_offset, SEEK_SET) != 0
        || fread(lhdr, 1, sizeof(lhdr), fp) != sizeof(lhdr) || rd_u32(lhdr) != ZIP_SIG_LOCAL) {
        fclose(fp);
        reader_storage_release();
        return ESP_FAIL;
    }

    uint16_t name_len = rd_u16(lhdr + 26);
    uint16_t extra_len = rd_u16(lhdr + 28);
    long data_off = (long)entry->local_hdr_offset + 30L + (long)name_len + (long)extra_len;
    if (fseek(fp, data_off, SEEK_SET) != 0) {
        fclose(fp);
        reader_storage_release();
        return ESP_FAIL;
    }

    uint8_t* out = (uint8_t*)heap_caps_malloc(
        (size_t)entry->uncomp_size + 1u, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (out == NULL) {
        fclose(fp);
        reader_storage_release();
        return ESP_ERR_NO_MEM;
    }

    esp_err_t res = ESP_OK;
    if (entry->comp_method == 0) {
        if (entry->uncomp_size > 0 && fread(out, 1, entry->uncomp_size, fp) != entry->uncomp_size) {
            res = ESP_FAIL;
        }
    } else {
        uint8_t* comp = (uint8_t*)heap_caps_malloc(
            entry->comp_size > 0 ? entry->comp_size : 1u, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
        if (comp == NULL) {
            res = ESP_ERR_NO_MEM;
        } else {
            if (entry->comp_size > 0 && fread(comp, 1, entry->comp_size, fp) != entry->comp_size) {
                res = ESP_FAIL;
            } else {
#ifndef READER_ZIP_USE_HOST_INFLATE
                size_t dec = tinfl_decompress_mem_to_mem(
                    out, entry->uncomp_size, comp, entry->comp_size, 0
                );
                if (dec == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED) {
                    res = ESP_FAIL;
                }
#else
                size_t dec
                    = reader_zip_host_inflate(out, entry->uncomp_size, comp, entry->comp_size);
                if (dec != entry->uncomp_size) {
                    res = ESP_FAIL;
                }
#endif
            }
            heap_caps_free(comp);
        }
    }

    fclose(fp);
    reader_storage_release();

    if (res != ESP_OK) {
        heap_caps_free(out);
        return res;
    }

    out[entry->uncomp_size] = '\0';
    *out_buf = out;
    *out_len = entry->uncomp_size;
    return ESP_OK;
}
