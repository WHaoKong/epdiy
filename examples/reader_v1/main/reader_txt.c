/**
 * @file reader_txt.c
 * @brief 256KB PSRAM sliding-window TXT engine with CJK Kinsoku line-breaking, .idx cache & TOC.
 */

#include "reader_txt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <esp_heap_caps.h>
#include <esp_log.h>

#include "reader_config.h"
#include "reader_font.h"
#include "reader_storage.h"

static const char* TAG = "reader_txt";

#define TXT_WIN_SIZE (256u * 1024u)
#define TXT_REFILL_MARGIN (16u * 1024u)
#define TXT_MAX_PAGES 32768u
#define TXT_TOC_SCAN_LIMIT (4u * 1024u * 1024u)  // Scan up to 4MB for chapters

typedef struct __attribute__((packed)) {
    char magic[4];  // "RIDX"
    uint16_t version;
    uint16_t font_size;
    uint16_t line_spacing;
    uint16_t margin_px;
    uint32_t file_size;
    uint32_t page_count;
    uint8_t encoding;
    uint8_t complete;
    uint16_t reserved;
} ridx_header_t;

static uint8_t* g_win = NULL;
static uint32_t* g_page_offsets = NULL;
static reader_toc_entry_t* g_toc = NULL;

static bool g_open = false;
static char g_path[READER_PATH_MAX] = "";          // Actual text stream path (.txt or .utxt)
static char g_logical_path[READER_PATH_MAX] = "";  // Logical book path for NVS progress/resume
static char g_name[READER_NAME_MAX] = "";
static uint32_t g_file_size = 0;
static uint32_t g_bom_len = 0;
static reader_encoding_t g_enc = RENC_UTF8;

static uint32_t g_win_start = 0;
static uint32_t g_win_len = 0;

static uint32_t g_page_count = 0;
static uint32_t g_cur_page = 0;
static bool g_idx_complete = false;
static bool g_idx_dirty = false;
static int g_toc_count = 0;

/* ============================================================================
 * CJK Kinsoku (标点避头尾) & Character Classification
 * ============================================================================ */

static bool is_no_line_start(uint32_t cp) {
    switch (cp) {
        case ',':
        case '.':
        case '!':
        case '?':
        case ';':
        case ':':
        case ')':
        case ']':
        case '}':
        case 0xFF0C:  // ，
        case 0x3002:  // 。
        case 0x3001:  // 、
        case 0xFF01:  // ！
        case 0xFF1F:  // ？
        case 0xFF1A:  // ：
        case 0xFF1B:  // ；
        case 0xFF09:  // ）
        case 0x300B:  // 》
        case 0x3011:  // 】
        case 0x300D:  // 」
        case 0x300F:  // 』
        case 0x201D:  // ”
        case 0x2019:  // ’
        case 0x2026:  // …
        case 0x2014:  // —
        case 0x00B7:  // ·
            return true;
        default:
            return false;
    }
}

static bool is_no_line_end(uint32_t cp) {
    switch (cp) {
        case '(':
        case '[':
        case '{':
        case 0xFF08:  // （
        case 0x300A:  // 《
        case 0x3010:  // 【
        case 0x300C:  // 「
        case 0x300E:  // 『
        case 0x201C:  // “
        case 0x2018:  // ‘
            return true;
        default:
            return false;
    }
}

static bool is_ascii_word_char(uint32_t cp) {
    return (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')
           || cp == '\'' || cp == '-';
}

/* ============================================================================
 * Sliding Window SD Loader (Zero open FILE* across idle)
 * ============================================================================ */

static bool ensure_window(uint32_t file_offset) {
    if (!g_open || g_win == NULL || file_offset >= g_file_size) {
        return false;
    }
    bool inside = (file_offset >= g_win_start)
                  && ((file_offset + TXT_REFILL_MARGIN <= g_win_start + g_win_len)
                      || (g_win_start + g_win_len >= g_file_size));
    if (inside && g_win_len > 0) {
        return true;
    }

    // Center slightly behind target offset so immediate prev-page also stays in PSRAM
    uint32_t new_start = (file_offset > 32768u) ? (file_offset - 32768u) : g_bom_len;
    if (g_enc == RENC_UTF16LE || g_enc == RENC_UTF16BE) {
        // Keep UTF-16 alignment relative to BOM
        if (((new_start - g_bom_len) & 1u) != 0) {
            new_start++;
        }
    }
    if (new_start > file_offset) {
        new_start = file_offset;
    }

    if (reader_storage_acquire() != ESP_OK) {
        return false;
    }
    FILE* fp = fopen(g_path, "rb");
    if (fp == NULL) {
        reader_storage_release();
        return false;
    }
    if (fseek(fp, (long)new_start, SEEK_SET) != 0) {
        fclose(fp);
        reader_storage_release();
        return false;
    }
    size_t got = fread(g_win, 1, TXT_WIN_SIZE, fp);
    fclose(fp);
    reader_storage_release();

    g_win_start = new_start;
    g_win_len = (uint32_t)got;
    return file_offset < g_win_start + g_win_len;
}

/* ============================================================================
 * Deterministic Page Measure + Render Core (Single Source of Truth)
 * ============================================================================ */

static uint32_t layout_page(uint32_t start_offset, EpdRect body_rect, bool draw, uint8_t* fb) {
    if (!ensure_window(start_offset)) {
        return 0;
    }

    reader_font_metrics_t fm;
    reader_font_get_metrics(&fm);
    const reader_settings_t* cfg = reader_config_get();

    int line_step = (fm.line_height * (int)cfg->line_spacing_pct) / 100;
    if (line_step < fm.pixel_height + 4) {
        line_step = fm.pixel_height + 4;
    }
    int para_gap = line_step / 3;
    int em_w = reader_font_get_advance(0x4E00);  // Width of CJK '一'
    if (em_w < 12) {
        em_w = fm.pixel_height;
    }

    const int max_x = body_rect.x + body_rect.width;
    const int max_y = body_rect.y + body_rect.height;
    int desc = (fm.descent < 0) ? -fm.descent : fm.descent;
    int cur_y = body_rect.y + fm.ascent;

    uint32_t pos = start_offset;
    bool at_para_start = (start_offset <= g_bom_len);
    if (!at_para_start && start_offset > g_win_start
        && g_win[start_offset - g_win_start - 1] == '\n') {
        at_para_start = true;
    }

    if (draw) {
        reader_font_begin_frame();
    }

    while (pos < g_file_size && cur_y <= max_y - desc) {
        if (!ensure_window(pos)) {
            break;
        }
        const uint8_t* base = g_win + (pos - g_win_start);
        size_t avail = (g_win_start + g_win_len) - pos;

        // First peek: handle blank line / paragraph indent
        int cur_x = body_rect.x;
        if (at_para_start && cfg->indent_para) {
            uint32_t first_cp = 0;
            reader_encoding_next_cp(g_enc, base, avail, &first_cp);
            if (first_cp != '\n' && first_cp != '\r' && first_cp != ' ' && first_cp != 0x3000
                && first_cp != '\t') {
                cur_x += em_w * 2;
            }
        }
        at_para_start = false;

        // Collect one display line into a small stack buffer (max 128 glyphs/line)
        typedef struct {
            uint32_t cp;
            int adv;
            uint32_t byte_end;
        } line_glyph_t;

        line_glyph_t line[128];
        int count = 0;
        int lx = cur_x;
        uint32_t scan = pos;
        bool hit_newline = false;

        while (scan < g_file_size && count < 127) {
            if (scan >= g_win_start + g_win_len) {
                break;
            }
            const uint8_t* p = g_win + (scan - g_win_start);
            size_t rem = (g_win_start + g_win_len) - scan;

            uint32_t cp = 0;
            size_t n = reader_encoding_next_cp(g_enc, p, rem, &cp);
            if (n == 0) {
                break;
            }

            if (cp == '\r') {
                scan += (uint32_t)n;
                if (scan < g_win_start + g_win_len) {
                    uint32_t nxt = 0;
                    size_t n2 = reader_encoding_next_cp(
                        g_enc, g_win + (scan - g_win_start), (g_win_start + g_win_len) - scan, &nxt
                    );
                    if (nxt == '\n') {
                        scan += (uint32_t)n2;
                    }
                }
                hit_newline = true;
                break;
            }
            if (cp == '\n') {
                scan += (uint32_t)n;
                hit_newline = true;
                break;
            }
            if (cp == 0xFEFF) {
                scan += (uint32_t)n;
                continue;
            }

            int adv = reader_font_get_advance(cp);
            if (lx + adv > max_x && count > 0) {
                // Kinsoku 1: allow one trailing closing punctuation to hang slightly if it fits
                // +10px
                if (is_no_line_start(cp) && lx + adv <= max_x + 12) {
                    line[count].cp = cp;
                    line[count].adv = adv;
                    line[count].byte_end = scan + (uint32_t)n;
                    count++;
                    lx += adv;
                    scan += (uint32_t)n;
                    break;
                }

                // Kinsoku 2: avoid stranding opening bracket at end of line
                if (count > 1 && is_no_line_end(line[count - 1].cp)) {
                    count--;
                    scan = line[count - 1].byte_end;
                    break;
                }

                // English word wrap: step back to last space if mid-word
                if (is_ascii_word_char(cp) && is_ascii_word_char(line[count - 1].cp)) {
                    int k = count - 1;
                    while (k > 0 && is_ascii_word_char(line[k].cp)) {
                        k--;
                    }
                    if (k > 0 && line[k].cp == ' ') {
                        count = k + 1;
                        scan = line[count - 1].byte_end;
                    }
                }
                break;
            }

            line[count].cp = cp;
            line[count].adv = adv;
            line[count].byte_end = scan + (uint32_t)n;
            count++;
            lx += adv;
            scan += (uint32_t)n;
        }

        // Draw collected line
        if (draw && fb != NULL) {
            int dx = cur_x;
            for (int i = 0; i < count; i++) {
                dx += reader_font_draw_cp(line[i].cp, dx, cur_y, 0x00, 0xFF, fb);
            }
        }

        if (scan == pos) {
            // Safety progress guard against degenerate narrow box
            const uint8_t* p = g_win + (pos - g_win_start);
            size_t rem = (g_win_start + g_win_len) - pos;
            uint32_t dummy = 0;
            size_t n = reader_encoding_next_cp(g_enc, p, rem, &dummy);
            pos += (uint32_t)(n > 0 ? n : 1);
        } else {
            pos = scan;
        }

        cur_y += line_step;
        if (hit_newline) {
            at_para_start = true;
            cur_y += para_gap;
        }
    }

    if (draw) {
        reader_font_end_frame();
    }
    return pos - start_offset;
}

/* ============================================================================
 * .idx Pagination Cache Load / Save
 * ============================================================================ */

static void make_idx_path(char* out, size_t out_len) {
    uint64_t h = reader_fnv1a64(g_path);
    snprintf(out, out_len, "%s/%016llx.idx", READER_IDX_DIR, (unsigned long long)h);
}

static bool try_load_idx(void) {
    if (reader_storage_acquire() != ESP_OK) {
        return false;
    }
    char idx_path[READER_PATH_MAX];
    make_idx_path(idx_path, sizeof(idx_path));
    FILE* fp = fopen(idx_path, "rb");
    if (fp == NULL) {
        reader_storage_release();
        return false;
    }

    ridx_header_t hdr;
    const reader_settings_t* cfg = reader_config_get();
    reader_font_metrics_t fm;
    reader_font_get_metrics(&fm);
    bool ok = false;
    if (fread(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr) && memcmp(hdr.magic, "RIDX", 4) == 0
        && hdr.version == 1 && hdr.file_size == g_file_size
        && hdr.font_size == (uint16_t)fm.pixel_height && hdr.line_spacing == cfg->line_spacing_pct
        && hdr.margin_px == cfg->margin_px && hdr.encoding == (uint8_t)g_enc && hdr.page_count > 0
        && hdr.page_count <= TXT_MAX_PAGES) {
        size_t need = (size_t)hdr.page_count * sizeof(uint32_t);
        if (fread(g_page_offsets, 1, need, fp) == need) {
            g_page_count = hdr.page_count;
            g_idx_complete = (hdr.complete != 0);
            g_idx_dirty = false;
            ok = true;
        }
    }
    fclose(fp);
    reader_storage_release();
    return ok;
}

static void save_idx(void) {
    if (!g_open || !g_idx_dirty || g_page_count == 0) {
        return;
    }
    if (reader_storage_acquire() != ESP_OK) {
        return;
    }
    char idx_path[READER_PATH_MAX];
    make_idx_path(idx_path, sizeof(idx_path));
    FILE* fp = fopen(idx_path, "wb");
    if (fp != NULL) {
        const reader_settings_t* cfg = reader_config_get();
        reader_font_metrics_t fm;
        reader_font_get_metrics(&fm);
        ridx_header_t hdr = {
            .magic = { 'R', 'I', 'D', 'X' },
            .version = 1,
            .font_size = (uint16_t)fm.pixel_height,
            .line_spacing = cfg->line_spacing_pct,
            .margin_px = cfg->margin_px,
            .file_size = g_file_size,
            .page_count = g_page_count,
            .encoding = (uint8_t)g_enc,
            .complete = g_idx_complete ? 1 : 0,
            .reserved = 0,
        };
        fwrite(&hdr, 1, sizeof(hdr), fp);
        fwrite(g_page_offsets, sizeof(uint32_t), g_page_count, fp);
        fclose(fp);
        g_idx_dirty = false;
    }
    reader_storage_release();
}

static bool advance_index_one_page(EpdRect body_rect) {
    if (g_idx_complete || g_page_count == 0 || g_page_count >= TXT_MAX_PAGES) {
        return false;
    }
    uint32_t cur_off = g_page_offsets[g_page_count - 1];
    uint32_t consumed = layout_page(cur_off, body_rect, false, NULL);
    uint32_t next_off = cur_off + consumed;
    if (consumed == 0 || next_off >= g_file_size) {
        g_idx_complete = true;
        g_idx_dirty = true;
        return false;
    }
    g_page_offsets[g_page_count++] = next_off;
    g_idx_dirty = true;
    return true;
}

static void ensure_indexed_to_offset(uint32_t target_offset, EpdRect body_rect) {
    if (g_page_count == 0) {
        g_page_offsets[0] = g_bom_len;
        g_page_count = 1;
        g_idx_complete = false;
        g_idx_dirty = true;
    }
    while (!g_idx_complete && g_page_offsets[g_page_count - 1] < target_offset
           && g_page_count < TXT_MAX_PAGES) {
        if (!advance_index_one_page(body_rect)) {
            break;
        }
    }
}

/* ============================================================================
 * Chapter TOC Extractor (UTF-8 / GBK / UTF-16 Chinese & English Headings)
 * ============================================================================ */

static size_t encode_utf8_cp(uint32_t cp, char* dst, size_t max_len) {
    if (cp < 0x80 && max_len >= 1) {
        dst[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800 && max_len >= 2) {
        dst[0] = (char)(0xC0 | (cp >> 6));
        dst[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000 && max_len >= 3) {
        dst[0] = (char)(0xE0 | (cp >> 12));
        dst[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    return 0;
}

static bool looks_like_chapter_title(const uint32_t* cps, int len) {
    if (len < 2 || len > 42) {
        return false;
    }
    // Chinese: 第...章 / 回 / 节 / 卷 / 集
    if (cps[0] == 0x7B2C) {  // '第'
        for (int i = 1; i < len && i < 14; i++) {
            uint32_t c = cps[i];
            if (c == 0x7AE0 || c == 0x56DE || c == 0x8282 || c == 0x5377 || c == 0x96C6) {
                return true;
            }
        }
    }
    // Common Chinese prologue/epilogue headings: 楔子 / 序言 / 序章 / 尾声 / 番外
    if ((cps[0] == 0x6954 && cps[1] == 0x5B50)
        || (cps[0] == 0x5E8F && (cps[1] == 0x8A00 || cps[1] == 0x7AE0))
        || (cps[0] == 0x5C3E && cps[1] == 0x58F0) || (cps[0] == 0x756A && cps[1] == 0x5916)) {
        return true;
    }
    // English: "Chapter " or "CHAPTER "
    if (len >= 8 && (cps[0] == 'C' || cps[0] == 'c') && (cps[1] == 'H' || cps[1] == 'h')
        && (cps[2] == 'A' || cps[2] == 'a') && (cps[3] == 'P' || cps[3] == 'p')
        && (cps[4] == 'T' || cps[4] == 't') && (cps[5] == 'E' || cps[5] == 'e')
        && (cps[6] == 'R' || cps[6] == 'r') && cps[7] == ' ') {
        return true;
    }
    // Markdown headings: "# Title", "## Section", "### Subsection"
    if (cps[0] == '#') {
        int h = 0;
        while (h < len && h < 6 && cps[h] == '#') {
            h++;
        }
        if (h < len && cps[h] == ' ' && h + 1 < len) {
            return true;
        }
    }
    return false;
}

static void scan_toc(void) {
    g_toc_count = 0;
    if (!g_open || g_toc == NULL) {
        return;
    }
    uint32_t limit = g_file_size < TXT_TOC_SCAN_LIMIT ? g_file_size : TXT_TOC_SCAN_LIMIT;
    uint32_t pos = g_bom_len;

    while (pos < limit && g_toc_count < READER_MAX_TOC_ENTRIES) {
        if (!ensure_window(pos)) {
            break;
        }
        uint32_t line_start = pos;
        uint32_t cps[48];
        int cp_len = 0;
        bool leading = true;

        while (pos < g_win_start + g_win_len && pos < limit) {
            uint32_t cp = 0;
            size_t n = reader_encoding_next_cp(
                g_enc, g_win + (pos - g_win_start), (g_win_start + g_win_len) - pos, &cp
            );
            if (n == 0) {
                break;
            }
            pos += (uint32_t)n;
            if (cp == '\n') {
                break;
            }
            if (cp == '\r') {
                continue;
            }
            if (leading && (cp == ' ' || cp == '\t' || cp == 0x3000)) {
                continue;
            }
            leading = false;
            if (cp_len < 46) {
                cps[cp_len++] = cp;
            }
        }

        if (looks_like_chapter_title(cps, cp_len)) {
            reader_toc_entry_t* e = &g_toc[g_toc_count++];
            e->byte_offset = line_start;
            size_t w = 0;
            for (int i = 0; i < cp_len && w + 4 < READER_TOC_TITLE_MAX; i++) {
                w += encode_utf8_cp(cps[i], e->title + w, READER_TOC_TITLE_MAX - 1 - w);
            }
            e->title[w] = '\0';
        }
    }
    ESP_LOGI(TAG, "Extracted %d TOC entries", g_toc_count);
}

/* ============================================================================
 * Public API
 * ============================================================================ */

esp_err_t reader_txt_init(void) {
    if (g_win == NULL) {
        g_win = (uint8_t*)heap_caps_malloc(TXT_WIN_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (g_page_offsets == NULL) {
        g_page_offsets = (uint32_t*)heap_caps_malloc(
            TXT_MAX_PAGES * sizeof(uint32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
    }
    if (g_toc == NULL) {
        g_toc = (reader_toc_entry_t*)heap_caps_malloc(
            READER_MAX_TOC_ENTRIES * sizeof(reader_toc_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
    }
    if (g_win == NULL || g_page_offsets == NULL || g_toc == NULL) {
        ESP_LOGE(TAG, "Failed to allocate TXT PSRAM buffers");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t reader_txt_open(const char* path, uint32_t resume_offset, EpdRect body_rect) {
    return reader_txt_open_ex(path, path, NULL, resume_offset, body_rect);
}

esp_err_t reader_txt_open_ex(
    const char* stream_path,
    const char* logical_book_path,
    const char* display_title,
    uint32_t resume_offset,
    EpdRect body_rect
) {
    if (stream_path == NULL || stream_path[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (g_open) {
        reader_txt_close();
    }

    if (reader_storage_acquire() != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }

    struct stat st;
    if (stat(stream_path, &st) != 0 || st.st_size <= 0) {
        reader_storage_release();
        return ESP_ERR_NOT_FOUND;
    }

    FILE* fp = fopen(stream_path, "rb");
    if (fp == NULL) {
        reader_storage_release();
        return ESP_ERR_NOT_FOUND;
    }
    size_t got = fread(g_win, 1, TXT_WIN_SIZE, fp);
    fclose(fp);
    reader_storage_release();

    g_open = true;
    snprintf(g_path, sizeof(g_path), "%s", stream_path);
    snprintf(
        g_logical_path,
        sizeof(g_logical_path),
        "%s",
        (logical_book_path != NULL && logical_book_path[0] != '\0') ? logical_book_path
                                                                    : stream_path
    );
    if (display_title != NULL && display_title[0] != '\0') {
        snprintf(g_name, sizeof(g_name), "%s", display_title);
    } else {
        const char* base = strrchr(g_logical_path, '/');
        snprintf(g_name, sizeof(g_name), "%s", base ? base + 1 : g_logical_path);
    }
    g_file_size = (uint32_t)st.st_size;
    g_win_start = 0;
    g_win_len = (uint32_t)got;

    size_t bom = 0;
    g_enc = reader_encoding_detect(g_win, g_win_len, &bom);
    g_bom_len = (uint32_t)bom;
    if (g_enc == RENC_GBK) {
        reader_encoding_ensure_gbk_table();
    }

    g_page_count = 0;
    g_cur_page = 0;
    g_idx_complete = false;
    g_idx_dirty = false;

    if (!try_load_idx()) {
        g_page_offsets[0] = g_bom_len;
        g_page_count = 1;
        g_idx_dirty = true;
    }

    uint32_t target
        = (resume_offset >= g_bom_len && resume_offset < g_file_size) ? resume_offset : g_bom_len;
    ensure_indexed_to_offset(target, body_rect);

    // Find page containing target offset
    g_cur_page = 0;
    for (uint32_t i = 0; i < g_page_count; i++) {
        if (g_page_offsets[i] <= target) {
            g_cur_page = i;
        } else {
            break;
        }
    }

    // Pre-index a couple of pages ahead so first Next Page feels instant
    for (int k = 0; k < 2 && g_cur_page + 1 >= g_page_count; k++) {
        advance_index_one_page(body_rect);
    }

    scan_toc();
    // Reload window around current page after TOC scan
    ensure_window(g_page_offsets[g_cur_page]);

    ESP_LOGI(
        TAG,
        "Opened %s (%lu bytes, %s, page %lu/%lu)",
        g_name,
        (unsigned long)g_file_size,
        reader_encoding_name(g_enc),
        (unsigned long)(g_cur_page + 1),
        (unsigned long)g_page_count
    );
    return ESP_OK;
}

void reader_txt_save_state(void) {
    if (!g_open) {
        return;
    }
    uint32_t off = reader_txt_current_offset();
    reader_config_save_progress(g_logical_path, off, g_cur_page, g_page_count);
    reader_config_set_resume(true, g_logical_path, off, g_cur_page);
    save_idx();
}

void reader_txt_close(void) {
    if (!g_open) {
        return;
    }
    reader_txt_save_state();
    g_open = false;
    g_path[0] = '\0';
    g_logical_path[0] = '\0';
    g_name[0] = '\0';
    g_page_count = 0;
    g_cur_page = 0;
    g_toc_count = 0;
}

bool reader_txt_is_open(void) {
    return g_open;
}

const char* reader_txt_book_path(void) {
    return g_logical_path;
}

const char* reader_txt_book_name(void) {
    return g_name;
}

reader_encoding_t reader_txt_encoding(void) {
    return g_enc;
}

uint32_t reader_txt_file_size(void) {
    return g_file_size;
}

uint32_t reader_txt_current_offset(void) {
    return (g_open && g_page_count > 0) ? g_page_offsets[g_cur_page] : 0;
}

uint32_t reader_txt_current_page(void) {
    return g_cur_page;
}

uint32_t reader_txt_indexed_pages(void) {
    return g_page_count;
}

bool reader_txt_index_complete(void) {
    return g_idx_complete;
}

int reader_txt_progress_percent(void) {
    if (!g_open || g_file_size == 0) {
        return 0;
    }
    uint32_t off = reader_txt_current_offset();
    if (g_idx_complete && g_cur_page + 1 >= g_page_count) {
        return 100;
    }
    return (int)(((uint64_t)off * 100ULL) / (uint64_t)g_file_size);
}

esp_err_t reader_txt_relayout(EpdRect body_rect) {
    if (!g_open) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t anchor = reader_txt_current_offset();
    g_page_offsets[0] = g_bom_len;
    g_page_count = 1;
    g_idx_complete = false;
    g_idx_dirty = true;
    ensure_indexed_to_offset(anchor, body_rect);

    g_cur_page = 0;
    for (uint32_t i = 0; i < g_page_count; i++) {
        if (g_page_offsets[i] <= anchor) {
            g_cur_page = i;
        } else {
            break;
        }
    }
    return ESP_OK;
}

bool reader_txt_next_page(EpdRect body_rect) {
    if (!g_open) {
        return false;
    }
    if (g_cur_page + 1 >= g_page_count) {
        if (!advance_index_one_page(body_rect)) {
            return false;
        }
    }
    g_cur_page++;
    return true;
}

bool reader_txt_prev_page(EpdRect body_rect) {
    (void)body_rect;
    if (!g_open || g_cur_page == 0) {
        return false;
    }
    g_cur_page--;
    return true;
}

bool reader_txt_goto_offset(uint32_t target_offset, EpdRect body_rect) {
    if (!g_open) {
        return false;
    }
    if (target_offset < g_bom_len) {
        target_offset = g_bom_len;
    }
    if (target_offset >= g_file_size) {
        target_offset = g_file_size - 1;
    }
    ensure_indexed_to_offset(target_offset, body_rect);
    uint32_t best = 0;
    for (uint32_t i = 0; i < g_page_count; i++) {
        if (g_page_offsets[i] <= target_offset) {
            best = i;
        } else {
            break;
        }
    }
    g_cur_page = best;
    return true;
}

int reader_txt_toc_count(void) {
    return g_toc_count;
}

const reader_toc_entry_t* reader_txt_toc_get(int idx) {
    if (idx < 0 || idx >= g_toc_count || g_toc == NULL) {
        return NULL;
    }
    return &g_toc[idx];
}

int reader_txt_current_toc_index(void) {
    if (!g_open || g_toc_count == 0) {
        return -1;
    }
    uint32_t off = reader_txt_current_offset();
    int cur = 0;
    for (int i = 0; i < g_toc_count; i++) {
        if (g_toc[i].byte_offset <= off) {
            cur = i;
        } else {
            break;
        }
    }
    return cur;
}

bool reader_txt_next_chapter(EpdRect body_rect) {
    if (!g_open || g_toc_count == 0) {
        return false;
    }
    int cur = reader_txt_current_toc_index();
    if (cur + 1 < g_toc_count) {
        return reader_txt_goto_offset(g_toc[cur + 1].byte_offset, body_rect);
    }
    return false;
}

bool reader_txt_prev_chapter(EpdRect body_rect) {
    if (!g_open || g_toc_count == 0) {
        return false;
    }
    int cur = reader_txt_current_toc_index();
    if (cur > 0) {
        return reader_txt_goto_offset(g_toc[cur - 1].byte_offset, body_rect);
    }
    return reader_txt_goto_offset(g_bom_len, body_rect);
}

void reader_txt_render_page(EpdRect body_rect, uint8_t* fb) {
    if (!g_open || g_page_count == 0 || fb == NULL) {
        return;
    }
    (void)layout_page(g_page_offsets[g_cur_page], body_rect, true, fb);
}
