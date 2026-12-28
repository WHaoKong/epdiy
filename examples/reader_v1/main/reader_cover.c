/**
 * @file reader_cover.c
 * @brief RCOV 240x320 4bpp book cover cache supporting EPUB, CBZ, images, and TXT/MD sidecars.
 */

#include "reader_cover.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <esp_heap_caps.h>
#include <esp_log.h>

#include "reader_cbz.h"
#include "reader_epub.h"
#include "reader_image.h"
#include "reader_storage.h"

static const char* TAG = "reader_cov";

static void make_cover_cache_path(const char* book_path, char* out, size_t out_len) {
    uint64_t h = reader_fnv1a64(book_path);
    snprintf(out, out_len, "%s/%016llx.cov", READER_COVER_DIR, (unsigned long long)h);
}

static bool load_raw_file(const char* path, uint8_t** out_buf, size_t* out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (reader_storage_acquire() != ESP_OK) {
        return false;
    }
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0 || st.st_size > 2 * 1024 * 1024) {
        reader_storage_release();
        return false;
    }
    FILE* fp = fopen(path, "rb");
    if (fp == NULL) {
        reader_storage_release();
        return false;
    }
    uint8_t* buf
        = (uint8_t*)heap_caps_malloc((size_t)st.st_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        fclose(fp);
        reader_storage_release();
        return false;
    }
    size_t got = fread(buf, 1, (size_t)st.st_size, fp);
    fclose(fp);
    reader_storage_release();
    if (got != (size_t)st.st_size) {
        heap_caps_free(buf);
        return false;
    }
    *out_buf = buf;
    *out_len = got;
    return true;
}

static bool try_load_sidecar_cover(const char* book_path, uint8_t** out_buf, size_t* out_len) {
    static const char* const EXTS[] = { ".jpg", ".jpeg", ".png", ".bmp" };
    const char* dot = strrchr(book_path, '.');
    size_t stem_len = (dot != NULL) ? (size_t)(dot - book_path) : strlen(book_path);
    if (stem_len + 8 >= READER_PATH_MAX) {
        return false;
    }

    char cand[READER_PATH_MAX];
    for (size_t i = 0; i < sizeof(EXTS) / sizeof(EXTS[0]); i++) {
        memcpy(cand, book_path, stem_len);
        snprintf(cand + stem_len, sizeof(cand) - stem_len, "%s", EXTS[i]);
        if (load_raw_file(cand, out_buf, out_len)) {
            return true;
        }
    }
    return false;
}

static void save_cover_cache(
    const char* cov_path, uint32_t src_size, bool has_pixels, const uint8_t* pixels_4bpp
) {
    if (reader_storage_acquire() != ESP_OK) {
        return;
    }
    FILE* fp = fopen(cov_path, "wb");
    if (fp != NULL) {
        rcov_header_t hdr = {
            .magic = { 'R', 'C', 'O', 'V' },
            .version = 1,
            .width = READER_COVER_W,
            .height = READER_COVER_H,
            .flags = has_pixels ? 1u : 0u,
            .src_size = src_size,
        };
        fwrite(&hdr, 1, sizeof(hdr), fp);
        if (has_pixels && pixels_4bpp != NULL) {
            fwrite(pixels_4bpp, 1, READER_COVER_4BPP_BYTES, fp);
        }
        fclose(fp);
    }
    reader_storage_release();
}

bool reader_cover_get(const reader_book_info_t* book, uint8_t* out_4bpp) {
    if (book == NULL || out_4bpp == NULL || book->is_dir) {
        return false;
    }

    char cov_path[READER_PATH_MAX];
    make_cover_cache_path(book->path, cov_path, sizeof(cov_path));

    // 1. Fast path: check cached .cov on SD (~3ms read, zero JPEG/PNG decode)
    if (reader_storage_acquire() == ESP_OK) {
        FILE* fp = fopen(cov_path, "rb");
        if (fp != NULL) {
            rcov_header_t hdr;
            bool hdr_ok
                = (fread(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr)
                   && memcmp(hdr.magic, "RCOV", 4) == 0 && hdr.version == 1
                   && hdr.width == READER_COVER_W && hdr.height == READER_COVER_H
                   && hdr.src_size == book->file_size);
            if (hdr_ok) {
                if ((hdr.flags & 1u) == 0) {
                    fclose(fp);
                    reader_storage_release();
                    return false;  // Valid negative cache: book has no cover
                }
                bool pix_ok
                    = (fread(out_4bpp, 1, READER_COVER_4BPP_BYTES, fp) == READER_COVER_4BPP_BYTES);
                fclose(fp);
                reader_storage_release();
                if (pix_ok) {
                    return true;
                }
            } else {
                fclose(fp);
                reader_storage_release();
            }
        } else {
            reader_storage_release();
        }
    }

    // 2. Cache miss: extract source image according to book format
    uint8_t* raw_img = NULL;
    size_t raw_len = 0;

    if (book->format == RBOOK_EPUB) {
        (void)reader_epub_extract_cover(book->path, &raw_img, &raw_len);
    } else if (book->format == RBOOK_CBZ) {
        (void)reader_cbz_extract_first_image(book->path, &raw_img, &raw_len);
    } else if (book->format == RBOOK_IMG) {
        (void)load_raw_file(book->path, &raw_img, &raw_len);
    } else if (book->format == RBOOK_TXT || book->format == RBOOK_MD) {
        (void)try_load_sidecar_cover(book->path, &raw_img, &raw_len);
    }

    if (raw_img == NULL || raw_len == 0) {
        save_cover_cache(cov_path, book->file_size, false, NULL);
        return false;
    }

    esp_err_t err = reader_image_decode_to_4bpp(
        raw_img, raw_len, READER_COVER_W, READER_COVER_H, true, out_4bpp
    );
    heap_caps_free(raw_img);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Cover decode failed for %s (%s)", book->name, esp_err_to_name(err));
        save_cover_cache(cov_path, book->file_size, false, NULL);
        return false;
    }

    save_cover_cache(cov_path, book->file_size, true, out_4bpp);
    ESP_LOGI(TAG, "Built 4bpp cover cache for %s", book->name);
    return true;
}
