/**
 * @file reader_cbz.c
 * @brief Natural-order CBZ comic & standalone image reader with 16-gray Floyd-Steinberg dithering.
 */

#include "reader_cbz.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include <esp_heap_caps.h>
#include <esp_log.h>

#include "reader_config.h"
#include "reader_image.h"
#include "reader_storage.h"
#include "reader_types.h"
#include "reader_zip.h"

static const char* TAG = "reader_cbz";

static bool g_open = false;
static bool g_is_single_image = false;
static char g_path[READER_PATH_MAX] = "";
static char g_name[READER_NAME_MAX] = "";
static reader_zip_t g_zip;
static uint32_t* g_page_indices = NULL;  // Sorted indices into g_zip.entries
static uint32_t g_total_pages = 0;
static uint32_t g_cur_page = 0;

static bool is_supported_image(const char* name) {
    if (name == NULL || strstr(name, "__MACOSX") != NULL) {
        return false;
    }
    const char* base = strrchr(name, '/');
    base = base ? (base + 1) : name;
    if (base[0] == '.' || base[0] == '\0') {
        return false;
    }
    const char* dot = strrchr(base, '.');
    if (dot == NULL) {
        return false;
    }
    return strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0
           || strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".bmp") == 0;
}

/** Natural-order comparator so "page2.jpg" sorts before "page10.jpg". */
static int natural_strcmp(const char* a, const char* b) {
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            unsigned long na = strtoul(a, (char**)&a, 10);
            unsigned long nb = strtoul(b, (char**)&b, 10);
            if (na != nb) {
                return (na < nb) ? -1 : 1;
            }
        } else {
            int ca = tolower((unsigned char)*a);
            int cb = tolower((unsigned char)*b);
            if (ca != cb) {
                return ca - cb;
            }
            a++;
            b++;
        }
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static const reader_zip_t* g_sort_zip = NULL;

static int cmp_zip_page_idx(const void* pa, const void* pb) {
    uint32_t ia = *(const uint32_t*)pa;
    uint32_t ib = *(const uint32_t*)pb;
    return natural_strcmp(g_sort_zip->entries[ia].name, g_sort_zip->entries[ib].name);
}

static uint32_t build_sorted_image_list(const reader_zip_t* z, uint32_t** out_indices) {
    *out_indices = NULL;
    if (z == NULL || z->entry_count == 0) {
        return 0;
    }
    uint32_t* arr = (uint32_t*)heap_caps_malloc(
        z->entry_count * sizeof(uint32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (arr == NULL) {
        return 0;
    }
    uint32_t cnt = 0;
    for (uint32_t i = 0; i < z->entry_count; i++) {
        if (is_supported_image(z->entries[i].name)) {
            arr[cnt++] = i;
        }
    }
    if (cnt > 1) {
        g_sort_zip = z;
        qsort(arr, cnt, sizeof(uint32_t), cmp_zip_page_idx);
        g_sort_zip = NULL;
    }
    if (cnt == 0) {
        heap_caps_free(arr);
        return 0;
    }
    *out_indices = arr;
    return cnt;
}

esp_err_t reader_cbz_open(const char* path, uint32_t resume_page) {
    if (path == NULL || path[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (g_open) {
        reader_cbz_close();
    }

    const char* dot = strrchr(path, '.');
    bool is_cbz = (dot != NULL && strcasecmp(dot, ".cbz") == 0);

    if (is_cbz) {
        esp_err_t err = reader_zip_open(path, &g_zip);
        if (err != ESP_OK) {
            return err;
        }
        g_total_pages = build_sorted_image_list(&g_zip, &g_page_indices);
        if (g_total_pages == 0) {
            reader_zip_close(&g_zip);
            return ESP_ERR_NOT_FOUND;
        }
        g_is_single_image = false;
    } else if (is_supported_image(path)) {
        g_is_single_image = true;
        g_total_pages = 1;
        g_page_indices = NULL;
    } else {
        return ESP_ERR_NOT_SUPPORTED;
    }

    g_open = true;
    snprintf(g_path, sizeof(g_path), "%s", path);
    const char* base = strrchr(path, '/');
    snprintf(g_name, sizeof(g_name), "%s", base ? base + 1 : path);
    g_cur_page = (resume_page < g_total_pages) ? resume_page : 0;

    ESP_LOGI(
        TAG,
        "Opened %s (%lu pages, start page %lu)",
        g_name,
        (unsigned long)g_total_pages,
        (unsigned long)(g_cur_page + 1)
    );
    return ESP_OK;
}

void reader_cbz_save_state(void) {
    if (!g_open) {
        return;
    }
    reader_config_save_progress(g_path, g_cur_page, g_cur_page, g_total_pages);
    reader_config_set_resume(true, g_path, g_cur_page, g_cur_page);
}

void reader_cbz_close(void) {
    if (!g_open) {
        return;
    }
    reader_cbz_save_state();
    if (g_page_indices != NULL) {
        heap_caps_free(g_page_indices);
        g_page_indices = NULL;
    }
    if (!g_is_single_image) {
        reader_zip_close(&g_zip);
    }
    g_open = false;
    g_total_pages = 0;
    g_cur_page = 0;
    g_path[0] = '\0';
    g_name[0] = '\0';
}

bool reader_cbz_is_open(void) {
    return g_open;
}

const char* reader_cbz_book_path(void) {
    return g_path;
}

const char* reader_cbz_book_name(void) {
    return g_name;
}

uint32_t reader_cbz_current_page(void) {
    return g_cur_page;
}

uint32_t reader_cbz_total_pages(void) {
    return g_total_pages;
}

int reader_cbz_progress_percent(void) {
    if (!g_open || g_total_pages == 0) {
        return 0;
    }
    return (int)(((uint64_t)(g_cur_page + 1u) * 100ULL) / (uint64_t)g_total_pages);
}

bool reader_cbz_next_page(int step) {
    if (!g_open || g_cur_page + 1 >= g_total_pages) {
        return false;
    }
    uint32_t next = g_cur_page + (uint32_t)(step > 0 ? step : 1);
    if (next >= g_total_pages) {
        next = g_total_pages - 1;
    }
    g_cur_page = next;
    return true;
}

bool reader_cbz_prev_page(int step) {
    if (!g_open || g_cur_page == 0) {
        return false;
    }
    uint32_t s = (uint32_t)(step > 0 ? step : 1);
    g_cur_page = (g_cur_page > s) ? (g_cur_page - s) : 0;
    return true;
}

static esp_err_t load_file_to_psram(const char* path, uint8_t** out_buf, size_t* out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (reader_storage_acquire() != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0 || st.st_size > 2 * 1024 * 1024) {
        reader_storage_release();
        return ESP_ERR_INVALID_SIZE;
    }
    FILE* fp = fopen(path, "rb");
    if (fp == NULL) {
        reader_storage_release();
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t* buf
        = (uint8_t*)heap_caps_malloc((size_t)st.st_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        fclose(fp);
        reader_storage_release();
        return ESP_ERR_NO_MEM;
    }
    size_t got = fread(buf, 1, (size_t)st.st_size, fp);
    fclose(fp);
    reader_storage_release();
    if (got != (size_t)st.st_size) {
        heap_caps_free(buf);
        return ESP_FAIL;
    }
    *out_buf = buf;
    *out_len = got;
    return ESP_OK;
}

esp_err_t reader_cbz_render_page(EpdRect body_rect, uint8_t* fb) {
    if (!g_open || fb == NULL || body_rect.width <= 0 || body_rect.height <= 0) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t* img_data = NULL;
    size_t img_len = 0;
    esp_err_t err = ESP_FAIL;

    if (g_is_single_image) {
        err = load_file_to_psram(g_path, &img_data, &img_len);
    } else if (g_page_indices != NULL && g_cur_page < g_total_pages) {
        const reader_zip_entry_t* ent = &g_zip.entries[g_page_indices[g_cur_page]];
        err = reader_zip_extract(&g_zip, ent, &img_data, &img_len);
    }
    if (err != ESP_OK) {
        return err;
    }

    size_t out_bytes = (size_t)((body_rect.width + 1) / 2) * (size_t)body_rect.height;
    uint8_t* dithered = (uint8_t*)heap_caps_malloc(out_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (dithered == NULL) {
        heap_caps_free(img_data);
        return ESP_ERR_NO_MEM;
    }

    err = reader_image_decode_to_4bpp(
        img_data, img_len, body_rect.width, body_rect.height, false, dithered
    );
    heap_caps_free(img_data);

    if (err == ESP_OK) {
        reader_image_blit_4bpp(
            body_rect.x, body_rect.y, body_rect.width, body_rect.height, dithered, fb
        );
    }
    heap_caps_free(dithered);
    return err;
}

esp_err_t reader_cbz_extract_first_image(
    const char* cbz_path, uint8_t** out_img, size_t* out_img_len
) {
    if (cbz_path == NULL || out_img == NULL || out_img_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_img = NULL;
    *out_img_len = 0;

    reader_zip_t z;
    esp_err_t err = reader_zip_open(cbz_path, &z);
    if (err != ESP_OK) {
        return err;
    }
    uint32_t* indices = NULL;
    uint32_t cnt = build_sorted_image_list(&z, &indices);
    if (cnt == 0) {
        reader_zip_close(&z);
        return ESP_ERR_NOT_FOUND;
    }

    err = reader_zip_extract(&z, &z.entries[indices[0]], out_img, out_img_len);
    heap_caps_free(indices);
    reader_zip_close(&z);
    return err;
}
