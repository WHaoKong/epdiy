/**
 * @file reader_font.c
 * @brief RBF1 sparse-indexed 4-bit grayscale Chinese font renderer with PSRAM LRU cache.
 */

#include "reader_font.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <epdiy.h>
#include <esp_heap_caps.h>
#include <esp_log.h>

#include "firasans_20.h"
#include "reader_encoding.h"
#include "reader_storage.h"
#include "reader_types.h"

static const char* TAG = "reader_font";

// 384 glyphs x 1536 bytes = 576 KB in PSRAM (handles up to ~52px 4bpp CJK glyphs)
#define RBF_CACHE_SLOTS 384
#define RBF_SLOT_MAX_BYTES 1536

typedef struct {
    uint32_t codepoint;
    uint32_t last_use;
    uint16_t data_len;
    uint8_t width;
    uint8_t height;
    int8_t x_offset;
    int8_t y_offset;
    uint8_t x_advance;
    bool valid;
} rbf_cache_meta_t;

static bool g_has_rbf = false;
static char g_rbf_path[READER_PATH_MAX] = "";
static char g_font_name[48] = "FiraSans_20 (Builtin)";
static rbf1_header_t g_hdr;
static rbf1_glyph_entry_t* g_index = NULL;  // Sorted array in PSRAM

static rbf_cache_meta_t* g_cache_meta = NULL;
static uint8_t* g_cache_pool = NULL;
static uint32_t g_lru_clock = 0;

// Active frame lazy file handle (always closed in reader_font_end_frame)
static FILE* g_frame_fp = NULL;
static bool g_frame_sd_acquired = false;

static void clear_cache(void) {
    if (g_cache_meta != NULL) {
        memset(g_cache_meta, 0, sizeof(rbf_cache_meta_t) * RBF_CACHE_SLOTS);
    }
    g_lru_clock = 0;
}

static void unload_rbf(void) {
    reader_font_end_frame();
    if (g_index != NULL) {
        heap_caps_free(g_index);
        g_index = NULL;
    }
    g_has_rbf = false;
    g_rbf_path[0] = '\0';
    snprintf(g_font_name, sizeof(g_font_name), "FiraSans_20 (Builtin)");
    clear_cache();
}

static const rbf1_glyph_entry_t* find_rbf_entry(uint32_t cp) {
    if (!g_has_rbf || g_index == NULL || g_hdr.glyph_count == 0) {
        return NULL;
    }
    uint32_t lo = 0;
    uint32_t hi = g_hdr.glyph_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint32_t mid_cp = g_index[mid].codepoint;
        if (mid_cp == cp) {
            return &g_index[mid];
        }
        if (mid_cp < cp) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

static int find_cache_slot(uint32_t cp) {
    for (int i = 0; i < RBF_CACHE_SLOTS; i++) {
        if (g_cache_meta[i].valid && g_cache_meta[i].codepoint == cp) {
            g_cache_meta[i].last_use = ++g_lru_clock;
            return i;
        }
    }
    return -1;
}

static int alloc_lru_slot(void) {
    int victim = 0;
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < RBF_CACHE_SLOTS; i++) {
        if (!g_cache_meta[i].valid) {
            return i;
        }
        if (g_cache_meta[i].last_use < oldest) {
            oldest = g_cache_meta[i].last_use;
            victim = i;
        }
    }
    return victim;
}

static int load_glyph_into_cache(const rbf1_glyph_entry_t* ent) {
    if (ent == NULL || ent->data_len > RBF_SLOT_MAX_BYTES) {
        return -1;
    }
    if (g_frame_fp == NULL) {
        if (reader_storage_acquire() != ESP_OK) {
            return -1;
        }
        g_frame_sd_acquired = true;
        g_frame_fp = fopen(g_rbf_path, "rb");
        if (g_frame_fp == NULL) {
            reader_storage_release();
            g_frame_sd_acquired = false;
            return -1;
        }
    }

    int slot = alloc_lru_slot();
    uint8_t* dst = g_cache_pool + (size_t)slot * RBF_SLOT_MAX_BYTES;
    if (ent->data_len > 0) {
        long abs_off = (long)(g_hdr.bitmap_offset + ent->data_offset);
        if (fseek(g_frame_fp, abs_off, SEEK_SET) != 0
            || fread(dst, 1, ent->data_len, g_frame_fp) != ent->data_len) {
            return -1;
        }
    }

    rbf_cache_meta_t* m = &g_cache_meta[slot];
    m->codepoint = ent->codepoint;
    m->last_use = ++g_lru_clock;
    m->data_len = ent->data_len;
    m->width = ent->width;
    m->height = ent->height;
    m->x_offset = ent->x_offset;
    m->y_offset = ent->y_offset;
    m->x_advance = ent->x_advance;
    m->valid = true;
    return slot;
}

static bool try_open_rbf_file(const char* path) {
    FILE* fp = fopen(path, "rb");
    if (fp == NULL) {
        return false;
    }

    rbf1_header_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr) || memcmp(hdr.magic, "RBF1", 4) != 0
        || hdr.version != 1 || (hdr.bpp != 4 && hdr.bpp != 1) || hdr.glyph_count == 0
        || hdr.glyph_count > 65536) {
        fclose(fp);
        return false;
    }

    size_t idx_bytes = (size_t)hdr.glyph_count * sizeof(rbf1_glyph_entry_t);
    rbf1_glyph_entry_t* idx
        = (rbf1_glyph_entry_t*)heap_caps_malloc(idx_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (idx == NULL) {
        fclose(fp);
        return false;
    }

    if (fseek(fp, (long)hdr.index_offset, SEEK_SET) != 0
        || fread(idx, 1, idx_bytes, fp) != idx_bytes) {
        heap_caps_free(idx);
        fclose(fp);
        return false;
    }
    fclose(fp);

    unload_rbf();
    g_hdr = hdr;
    g_index = idx;
    g_has_rbf = true;
    snprintf(g_rbf_path, sizeof(g_rbf_path), "%s", path);

    const char* base = strrchr(path, '/');
    snprintf(
        g_font_name, sizeof(g_font_name), "%s (%upx)", base ? base + 1 : path, hdr.pixel_height
    );
    ESP_LOGI(
        TAG,
        "Loaded RBF1 font %s: %lu glyphs, %ubpp, h=%u",
        g_font_name,
        (unsigned long)hdr.glyph_count,
        hdr.bpp,
        hdr.pixel_height
    );
    return true;
}

esp_err_t reader_font_init(void) {
    if (g_cache_meta == NULL) {
        g_cache_meta = (rbf_cache_meta_t*)heap_caps_calloc(
            RBF_CACHE_SLOTS, sizeof(rbf_cache_meta_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
    }
    if (g_cache_pool == NULL) {
        g_cache_pool = (uint8_t*)heap_caps_malloc(
            (size_t)RBF_CACHE_SLOTS * RBF_SLOT_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
    }
    if (g_cache_meta == NULL || g_cache_pool == NULL) {
        ESP_LOGE(TAG, "Failed to allocate PSRAM glyph cache");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t reader_font_load(uint16_t desired_px) {
    if (reader_storage_acquire() != ESP_OK) {
        unload_rbf();
        return ESP_OK;  // Graceful fallback to built-in FiraSans_20
    }

    // 1. Exact filename match: /sdcard/.reader/fonts/reader_<px>.rbf
    char candidate[READER_PATH_MAX];
    snprintf(
        candidate, sizeof(candidate), "%s/reader_%u.rbf", READER_FONT_DIR, (unsigned)desired_px
    );
    if (try_open_rbf_file(candidate)) {
        reader_storage_release();
        return ESP_OK;
    }

    // 2. Otherwise pick the closest pixel_height among all *.rbf files in /sdcard/.reader/fonts/
    char best_path[READER_PATH_MAX] = "";
    int best_diff = 9999;

    DIR* dir = opendir(READER_FONT_DIR);
    if (dir != NULL) {
        struct dirent* ent;
        while ((ent = readdir(dir)) != NULL) {
            const char* dot = strrchr(ent->d_name, '.');
            if (dot == NULL || strcasecmp(dot, ".rbf") != 0) {
                continue;
            }
            snprintf(candidate, sizeof(candidate), "%s/%.160s", READER_FONT_DIR, ent->d_name);
            FILE* fp = fopen(candidate, "rb");
            if (fp == NULL) {
                continue;
            }
            rbf1_header_t hdr;
            if (fread(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr) && memcmp(hdr.magic, "RBF1", 4) == 0
                && hdr.version == 1) {
                int diff = abs((int)hdr.pixel_height - (int)desired_px);
                if (diff < best_diff) {
                    best_diff = diff;
                    snprintf(best_path, sizeof(best_path), "%s", candidate);
                }
            }
            fclose(fp);
        }
        closedir(dir);
    }

    if (best_path[0] != '\0') {
        try_open_rbf_file(best_path);
    } else {
        unload_rbf();
    }

    reader_storage_release();
    return ESP_OK;
}

void reader_font_get_metrics(reader_font_metrics_t* out_metrics) {
    if (out_metrics == NULL) {
        return;
    }
    if (g_has_rbf) {
        out_metrics->pixel_height = g_hdr.pixel_height;
        out_metrics->ascent = g_hdr.ascent;
        out_metrics->descent = g_hdr.descent;
        out_metrics->line_height = g_hdr.line_height;
        out_metrics->using_rbf = true;
        out_metrics->glyph_count = g_hdr.glyph_count;
    } else {
        out_metrics->pixel_height = FiraSans_20.ascender - FiraSans_20.descender;
        out_metrics->ascent = FiraSans_20.ascender;
        out_metrics->descent = FiraSans_20.descender;
        out_metrics->line_height = FiraSans_20.advance_y;
        out_metrics->using_rbf = false;
        out_metrics->glyph_count = 0;
    }
}

const char* reader_font_active_name(void) {
    return g_font_name;
}

void reader_font_begin_frame(void) {
    // Lazy file open happens on first cache miss inside load_glyph_into_cache()
}

void reader_font_end_frame(void) {
    if (g_frame_fp != NULL) {
        fclose(g_frame_fp);
        g_frame_fp = NULL;
    }
    if (g_frame_sd_acquired) {
        reader_storage_release();
        g_frame_sd_acquired = false;
    }
}

int reader_font_get_advance(uint32_t cp) {
    if (cp == '\t') {
        return reader_font_get_advance(' ') * 4;
    }
    if (g_has_rbf) {
        const rbf1_glyph_entry_t* ent = find_rbf_entry(cp);
        if (ent != NULL) {
            return ent->x_advance;
        }
        return (cp >= 0x2E80) ? (int)g_hdr.pixel_height : (int)(g_hdr.pixel_height / 2 + 2);
    }

    const EpdGlyph* g = epd_get_glyph(&FiraSans_20, cp);
    if (g != NULL) {
        return g->advance_x;
    }
    return (cp >= 0x2E80) ? 28 : 16;
}

int reader_font_measure_utf8(const char* utf8) {
    if (utf8 == NULL) {
        return 0;
    }
    int w = 0;
    const uint8_t* p = (const uint8_t*)utf8;
    size_t rem = strlen(utf8);
    while (rem > 0) {
        uint32_t cp = 0;
        size_t n = reader_encoding_next_cp(RENC_UTF8, p, rem, &cp);
        if (n == 0) {
            break;
        }
        w += reader_font_get_advance(cp);
        p += n;
        rem -= n;
    }
    return w;
}

static void draw_missing_box(int x, int y_baseline, int box_h, uint8_t fg_color, uint8_t* fb) {
    int h = (box_h * 3) / 4;
    if (h < 10) {
        h = 10;
    }
    EpdRect r = { .x = x + 2, .y = y_baseline - h, .width = h - 4, .height = h };
    epd_draw_rect(r, fg_color, fb);
}

static int draw_rbf_cp(
    uint32_t cp, int x, int y_baseline, uint8_t fg_color, uint8_t bg_color, uint8_t* fb
) {
    const rbf1_glyph_entry_t* ent = find_rbf_entry(cp);
    if (ent == NULL) {
        int adv = reader_font_get_advance(cp);
        if (cp > 0x20 && cp != 0x3000) {
            draw_missing_box(x, y_baseline, g_hdr.pixel_height, fg_color, fb);
        }
        return adv;
    }

    if (ent->width == 0 || ent->height == 0 || ent->data_len == 0) {
        return ent->x_advance;
    }

    int slot = find_cache_slot(cp);
    if (slot < 0) {
        slot = load_glyph_into_cache(ent);
    }
    if (slot < 0) {
        draw_missing_box(x, y_baseline, g_hdr.pixel_height, fg_color, fb);
        return ent->x_advance;
    }

    const rbf_cache_meta_t* m = &g_cache_meta[slot];
    const uint8_t* bmp = g_cache_pool + (size_t)slot * RBF_SLOT_MAX_BYTES;
    int x0 = x + m->x_offset;
    int y0 = y_baseline - m->y_offset;

    uint8_t fg_nib = (uint8_t)(fg_color >> 4);
    uint8_t bg_nib = (uint8_t)(bg_color >> 4);
    int row_bytes = (g_hdr.bpp == 4) ? ((m->width + 1) / 2) : ((m->width + 7) / 8);

    for (int row = 0; row < m->height; row++) {
        const uint8_t* rptr = bmp + row * row_bytes;
        int py = y0 + row;
        for (int col = 0; col < m->width; col++) {
            uint8_t alpha = 0;
            if (g_hdr.bpp == 4) {
                uint8_t b = rptr[col >> 1];
                alpha = (col & 1) ? (b & 0x0Fu) : (uint8_t)(b >> 4);
            } else {
                alpha = ((rptr[col >> 3] >> (7 - (col & 7))) & 1u) ? 15u : 0u;
            }
            if (alpha == 0) {
                continue;
            }
            uint8_t nib
                = (uint8_t)(((uint32_t)bg_nib * (15u - alpha) + (uint32_t)fg_nib * alpha + 7u)
                            / 15u);
            epd_draw_pixel(x0 + col, py, (uint8_t)((nib << 4) | nib), fb);
        }
    }
    return m->x_advance;
}

static int draw_builtin_cp(
    uint32_t cp, int x, int y_baseline, uint8_t fg_color, uint8_t bg_color, uint8_t* fb
) {
    const EpdGlyph* g = epd_get_glyph(&FiraSans_20, cp);
    if (g == NULL) {
        int adv = reader_font_get_advance(cp);
        if (cp > 0x20 && cp != 0x3000) {
            draw_missing_box(x, y_baseline, 26, fg_color, fb);
        }
        return adv;
    }

    char utf8[5] = { 0 };
    if (cp < 0x80) {
        utf8[0] = (char)cp;
    } else if (cp < 0x800) {
        utf8[0] = (char)(0xC0 | (cp >> 6));
        utf8[1] = (char)(0x80 | (cp & 0x3F));
    } else {
        utf8[0] = (char)(0xE0 | (cp >> 12));
        utf8[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        utf8[2] = (char)(0x80 | (cp & 0x3F));
    }

    EpdFontProperties props = epd_font_properties_default();
    props.fg_color = (uint8_t)(fg_color >> 4);
    props.bg_color = (uint8_t)(bg_color >> 4);
    int cx = x;
    int cy = y_baseline;
    epd_write_string(&FiraSans_20, utf8, &cx, &cy, fb, &props);
    return g->advance_x;
}

int reader_font_draw_cp(
    uint32_t cp, int x, int y_baseline, uint8_t fg_color, uint8_t bg_color, uint8_t* fb
) {
    if (cp == '\t') {
        return reader_font_get_advance(' ') * 4;
    }
    if (g_has_rbf) {
        return draw_rbf_cp(cp, x, y_baseline, fg_color, bg_color, fb);
    }
    return draw_builtin_cp(cp, x, y_baseline, fg_color, bg_color, fb);
}

int reader_font_draw_utf8(
    const char* utf8,
    int x,
    int y_baseline,
    int max_x,
    uint8_t fg_color,
    uint8_t bg_color,
    uint8_t* fb
) {
    if (utf8 == NULL || fb == NULL) {
        return x;
    }
    int cx = x;
    int ellipsis_w = reader_font_measure_utf8("...");
    const uint8_t* p = (const uint8_t*)utf8;
    size_t rem = strlen(utf8);

    while (rem > 0) {
        uint32_t cp = 0;
        size_t n = reader_encoding_next_cp(RENC_UTF8, p, rem, &cp);
        if (n == 0) {
            break;
        }
        int adv = reader_font_get_advance(cp);
        if (max_x > 0 && cx + adv > max_x) {
            if (cx + ellipsis_w <= max_x + 4) {
                reader_font_draw_utf8("...", cx, y_baseline, 0, fg_color, bg_color, fb);
            }
            break;
        }
        cx += reader_font_draw_cp(cp, cx, y_baseline, fg_color, bg_color, fb);
        p += n;
        rem -= n;
    }
    return cx;
}
