/**
 * @file reader_ui.c
 * @brief Modular E-Reader UI views: 3x3 Cover Grid / List Bookshelf with subdirectories,
 *        TXT/MD/EPUB Reader, CBZ/Image Comic Reader, TOC, Settings Menu, Wi-Fi, USB-C, Diag.
 */

#include "reader_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <reader_v1_board.h>

#include "reader_cbz.h"
#include "reader_config.h"
#include "reader_cover.h"
#include "reader_display.h"
#include "reader_epub.h"
#include "reader_font.h"
#include "reader_image.h"
#include "reader_ota.h"
#include "reader_power.h"
#include "reader_storage.h"
#include "reader_txt.h"
#include "reader_usb_msc.h"
#include "reader_wifi.h"

static const char* TAG = "reader_ui";

typedef enum {
    RVIEW_BOOKSHELF = 0,
    RVIEW_READER,
    RVIEW_CBZ,
    RVIEW_TOC,
    RVIEW_MENU,
    RVIEW_DIAG,
    RVIEW_WIFI,
    RVIEW_USB,
} reader_view_t;

typedef enum {
    MENU_TOC = 0,
    MENU_SHELF_MODE,
    MENU_FONT_SIZE,
    MENU_LINE_SPACING,
    MENU_FULL_REFRESH_N,
    MENU_VCOM,
    MENU_AUTO_SLEEP,
    MENU_LED_FEEDBACK,
    MENU_SD_SPEED,
    MENU_FULL_CLEAR,
    MENU_RESCAN_SD,
    MENU_WIFI_XFER,
    MENU_USB_MSC,
    MENU_SD_OTA,
    MENU_DIAG,
    MENU_HOME_OR_SLEEP,
    MENU_ITEM_COUNT,
} menu_item_t;

static reader_view_t g_view = RVIEW_BOOKSHELF;
static reader_view_t g_return_view = RVIEW_BOOKSHELF;

static char g_cur_dir[READER_PATH_MAX] = READER_SD_MOUNT;
static reader_book_info_t* g_books = NULL;
static uint8_t* g_cover_buf = NULL;  // 38.4 KB PSRAM scratch for 240x320 4bpp cover blitting
static int g_book_count = 0;
static int g_book_sel = 0;
static int g_toc_sel = 0;
static int g_menu_sel = 0;

static char g_toast[96] = "";
static char g_diag_last_key[64] = "(press any Plan C button)";
static uint16_t g_diag_last_mask = 0;

static const uint16_t FONT_SIZES[] = { 24, 28, 32, 36, 40, 48 };
static const uint16_t LINE_SPACINGS[] = { 125, 135, 145, 160, 175 };
static const uint8_t REFRESH_COUNTS[] = { 1, 3, 6, 10, 15 };
static const uint8_t SLEEP_MINS[] = { 0, 5, 10, 15, 30 };

static const char* format_badge(reader_book_format_t fmt) {
    switch (fmt) {
        case RBOOK_DIR:
            return "[DIR]";
        case RBOOK_TXT:
            return "[TXT]";
        case RBOOK_MD:
            return "[MD]";
        case RBOOK_EPUB:
            return "[EPUB]";
        case RBOOK_CBZ:
            return "[CBZ]";
        case RBOOK_IMG:
            return "[IMG]";
        case RBOOK_PDF:
            return "[PDF]";
        default:
            return "[FILE]";
    }
}

static const char* key_name(reader_key_action_t act) {
    switch (act) {
        case RKEY_UP:
            return "UP";
        case RKEY_DOWN:
            return "DOWN";
        case RKEY_LEFT:
            return "LEFT";
        case RKEY_RIGHT:
            return "RIGHT";
        case RKEY_OK:
            return "OK";
        case RKEY_BACK:
            return "BACK";
        case RKEY_MENU:
            return "MENU";
        case RKEY_AUX1:
            return "AUX1";
        case RKEY_AUX2:
            return "AUX2";
        case RKEY_PWR:
            return "PWR";
        default:
            return "NONE";
    }
}

static const char* press_name(reader_key_press_t p) {
    switch (p) {
        case RPRESS_LONG:
            return "LONG";
        case RPRESS_REPEAT:
            return "REPEAT";
        default:
            return "SHORT";
    }
}

static EpdRect get_reader_body_rect(void) {
    const reader_settings_t* cfg = reader_config_get();
    int m = (int)cfg->margin_px;
    int W = reader_disp_width();
    int H = reader_disp_height();
    EpdRect r = {
        .x = m,
        .y = 86,
        .width = W - 2 * m,
        .height = H - 86 - 78,
    };
    return r;
}

static EpdRect get_cbz_body_rect(void) {
    int W = reader_disp_width();
    int H = reader_disp_height();
    EpdRect r = {
        .x = 4,
        .y = 74,
        .width = W - 8,
        .height = H - 74 - 58,
    };
    return r;
}

static void format_clock(char* buf, size_t len) {
    struct tm now = { 0 };
    if (reader_v1_rtc_get_time(&now) == ESP_OK) {
        snprintf(buf, len, "%02d:%02d", now.tm_hour, now.tm_min);
    } else {
        snprintf(buf, len, "--:--");
    }
}

static void draw_top_status_bar(const char* left_title) {
    uint8_t* fb = reader_disp_fb();
    int W = reader_disp_width();
    int bat_pct = reader_power_get_battery_pct();
    reader_v1_charge_state_t chrg = reader_power_get_charge_state();

    char clk[16];
    format_clock(clk, sizeof(clk));

    char right_str[64];
    snprintf(
        right_str,
        sizeof(right_str),
        "%s%s  %d%%%s",
        reader_wifi_is_active() ? "[WiFi] " : "",
        clk,
        bat_pct,
        (chrg == READER_CHARGE_CHARGING) ? "+" : (chrg == READER_CHARGE_FULL ? "*" : "")
    );

    int rw = reader_font_measure_utf8(right_str);
    int bat_x = W - 32 - 42;
    int right_x = bat_x - 14 - rw;

    reader_font_begin_frame();
    reader_font_draw_utf8(left_title, 32, 52, right_x - 20, 0x00, 0xFF, fb);
    reader_font_draw_utf8(right_str, right_x, 52, bat_x - 8, 0x00, 0xFF, fb);
    reader_font_end_frame();

    reader_disp_draw_battery(bat_x, 26, 42, 24, bat_pct, chrg == READER_CHARGE_CHARGING);
    epd_draw_hline(24, 70, W - 48, 0x00, fb);
}

static void show_notice_banner(const char* title, const char* subtitle) {
    reader_disp_lock();
    reader_disp_clear_fb();
    uint8_t* fb = reader_disp_fb();
    int W = reader_disp_width();
    int H = reader_disp_height();

    EpdRect box = { .x = 80, .y = H / 2 - 140, .width = W - 160, .height = 240 };
    reader_disp_draw_thick_rect(box, 3, 0x00);

    reader_font_begin_frame();
    reader_font_draw_utf8(title, 120, H / 2 - 40, W - 120, 0x00, 0xFF, fb);
    if (subtitle != NULL) {
        reader_font_draw_utf8(subtitle, 120, H / 2 + 30, W - 120, 0x33, 0xFF, fb);
    }
    reader_font_end_frame();
    reader_disp_flush(false);
    reader_disp_unlock();
}

static int calc_book_progress_pct(const reader_book_info_t* b, bool* out_has_prog) {
    if (out_has_prog != NULL) {
        *out_has_prog = false;
    }
    if (b == NULL || b->is_dir) {
        return 0;
    }
    reader_book_progress_t prog;
    if (!reader_config_load_progress(b->path, &prog)) {
        return 0;
    }
    if (out_has_prog != NULL) {
        *out_has_prog = true;
    }
    int pct = 0;
    if ((b->format == RBOOK_EPUB || b->format == RBOOK_CBZ || b->format == RBOOK_IMG)
        && prog.total_pages > 0) {
        pct = (int)(((uint64_t)(prog.page_index + 1u) * 100ULL) / (uint64_t)prog.total_pages);
    } else if (b->file_size > 0) {
        pct = (int)(((uint64_t)prog.byte_offset * 100ULL) / (uint64_t)b->file_size);
    }
    return (pct > 100) ? 100 : pct;
}

static void draw_fallback_cover(
    const reader_book_info_t* b, int cx, int cy, int cw, int ch, uint8_t* fb
) {
    if (b->is_dir) {
        // Stylized folder icon inside cover box
        EpdRect tab = { .x = cx + 20, .y = cy + 68, .width = 86, .height = 28 };
        epd_fill_rect(tab, 0x33, fb);
        EpdRect body = { .x = cx + 20, .y = cy + 94, .width = cw - 40, .height = 156 };
        epd_fill_rect(body, 0xEE, fb);
        reader_disp_draw_thick_rect(body, 3, 0x00);
        reader_font_draw_utf8("FOLDER", cx + 44, cy + 165, cx + cw - 30, 0x22, 0xEE, fb);
        reader_font_draw_utf8(b->name, cx + 32, cy + 220, cx + cw - 30, 0x00, 0xEE, fb);
        return;
    }

    // Typographic paperback book cover for TXT / MD / coverless EPUB
    EpdRect outer = { .x = cx, .y = cy, .width = cw, .height = ch };
    epd_fill_rect(outer, 0xF5, fb);
    reader_disp_draw_thick_rect(outer, 2, 0x00);

    // Book spine groove & inner frame
    epd_draw_vline(cx + 18, cy + 2, ch - 4, 0x44, fb);
    epd_draw_vline(cx + 21, cy + 2, ch - 4, 0xAA, fb);
    EpdRect inner = { .x = cx + 30, .y = cy + 16, .width = cw - 44, .height = ch - 32 };
    epd_draw_rect(inner, 0x66, fb);

    // Format badge pill at top
    EpdRect badge = { .x = cx + 42, .y = cy + 32, .width = 110, .height = 38 };
    epd_fill_rect(badge, 0x22, fb);
    reader_font_draw_utf8(format_badge(b->format), cx + 52, cy + 60, cx + cw - 20, 0xFF, 0x22, fb);

    // Title in middle of cover
    reader_font_draw_utf8(b->name, cx + 38, cy + 150, cx + cw - 22, 0x00, 0xF5, fb);
    epd_draw_hline(cx + 42, cy + ch - 68, cw - 66, 0x88, fb);

    char sz_str[32];
    if (b->file_size >= 1024 * 1024) {
        snprintf(sz_str, sizeof(sz_str), "%.1f MB", (double)b->file_size / (1024.0 * 1024.0));
    } else {
        snprintf(sz_str, sizeof(sz_str), "%lu KB", (unsigned long)((b->file_size + 1023u) / 1024u));
    }
    reader_font_draw_utf8(sz_str, cx + 42, cy + ch - 34, cx + cw - 22, 0x44, 0xF5, fb);
}

/* ============================================================================
 * Bookshelf Renderer (3x3 Cover Grid OR 12-Row Compact List + Subdirectories)
 * ============================================================================ */

static void render_bookshelf(bool force_full) {
    reader_disp_clear_fb();
    uint8_t* fb = reader_disp_fb();
    int W = reader_disp_width();
    int H = reader_disp_height();
    bool grid_mode = (reader_config_get()->shelf_grid_mode != 0);

    char top_title[96];
    if (strcmp(g_cur_dir, READER_SD_MOUNT) == 0) {
        snprintf(top_title, sizeof(top_title), "EPDiy-Reader V1  |  Bookshelf");
    } else {
        snprintf(
            top_title, sizeof(top_title), "Folder: %.85s", g_cur_dir + strlen(READER_SD_MOUNT)
        );
    }
    draw_top_status_bar(top_title);

    reader_font_begin_frame();

    const int per_page = grid_mode ? 9 : 12;
    int cur_pg = (g_book_count > 0) ? (g_book_sel / per_page + 1) : 1;
    int tot_pg = (g_book_count > 0) ? ((g_book_count + per_page - 1) / per_page) : 1;

    char info[128];
    snprintf(
        info,
        sizeof(info),
        "%d items (P.%d/%d)  |  %s  |  %s",
        g_book_count,
        cur_pg,
        tot_pg,
        grid_mode ? "3x3 Covers" : "List",
        reader_font_active_name()
    );
    reader_font_draw_utf8(info, 32, 108, W - 32, 0x33, 0xFF, fb);
    epd_draw_hline(24, 122, W - 48, 0x88, fb);

    if (g_book_count == 0) {
        reader_font_draw_utf8("Folder is empty", 60, 320, W - 60, 0x00, 0xFF, fb);
        reader_font_draw_utf8(
            "Copy .txt / .md / .epub / .cbz via MicroSD or Menu -> Wi-Fi Transfer.",
            60,
            385,
            W - 60,
            0x44,
            0xFF,
            fb
        );
        reader_font_draw_utf8(
            "Press MENU or hold OK for Settings, Wi-Fi Transfer & Diagnostics.",
            60,
            455,
            W - 60,
            0x22,
            0xFF,
            fb
        );
    } else if (grid_mode) {
        int page_start = (g_book_sel / per_page) * per_page;
        for (int i = 0; i < per_page && (page_start + i) < g_book_count; i++) {
            int idx = page_start + i;
            const reader_book_info_t* b = &g_books[idx];
            int row = i / 3;
            int col = i % 3;
            int cell_x = 26 + col * 340;
            int cell_y = 136 + row * 410;
            int cell_w = 322;
            int cell_h = 394;
            bool sel = (idx == g_book_sel);

            int cov_x = cell_x + (cell_w - READER_COVER_W) / 2;
            int cov_y = cell_y + 10;

            bool has_cov = false;
            if (!b->is_dir && g_cover_buf != NULL) {
                // Close active font handle before cover SD access to preserve zero-conflict IO
                reader_font_end_frame();
                has_cov = reader_cover_get(b, g_cover_buf);
                reader_font_begin_frame();
            }

            if (has_cov) {
                reader_image_blit_4bpp(
                    cov_x, cov_y, READER_COVER_W, READER_COVER_H, g_cover_buf, fb
                );
                EpdRect cframe
                    = { .x = cov_x, .y = cov_y, .width = READER_COVER_W, .height = READER_COVER_H };
                epd_draw_rect(cframe, 0x00, fb);
            } else {
                draw_fallback_cover(b, cov_x, cov_y, READER_COVER_W, READER_COVER_H, fb);
            }

            // Title & progress strip below cover
            EpdRect strip = {
                .x = cell_x + 4, .y = cov_y + READER_COVER_H + 4, .width = cell_w - 8, .height = 56
            };
            if (sel) {
                epd_fill_rect(strip, 0x11, fb);
                EpdRect outer = { .x = cell_x, .y = cell_y, .width = cell_w, .height = cell_h };
                reader_disp_draw_thick_rect(outer, 4, 0x00);
            } else {
                EpdRect outer = { .x = cell_x, .y = cell_y, .width = cell_w, .height = cell_h };
                epd_draw_rect(outer, 0xCC, fb);
            }

            reader_font_draw_utf8(
                b->name,
                cell_x + 12,
                cov_y + READER_COVER_H + 38,
                cell_x + cell_w - 12,
                sel ? 0xFF : 0x00,
                sel ? 0x11 : 0xFF,
                fb
            );

            bool has_prog = false;
            int pct = calc_book_progress_pct(b, &has_prog);
            if (!b->is_dir && has_prog) {
                reader_disp_draw_progress_bar(
                    cell_x + 12, cov_y + READER_COVER_H + 48, cell_w - 24, 8, pct
                );
            }
        }
    } else {
        int list_top = 140;
        int row_h = 98;
        int page_start = (g_book_sel / per_page) * per_page;
        for (int i = 0; i < per_page && (page_start + i) < g_book_count; i++) {
            int idx = page_start + i;
            const reader_book_info_t* b = &g_books[idx];
            int ry = list_top + i * row_h;
            bool sel = (idx == g_book_sel);

            EpdRect box = { .x = 28, .y = ry, .width = W - 56, .height = row_h - 10 };
            if (sel) {
                epd_fill_rect(box, 0x11, fb);
            } else {
                epd_draw_rect(box, 0xAA, fb);
            }

            uint8_t fg = sel ? 0xFF : 0x00;
            uint8_t bg = sel ? 0x11 : 0xFF;

            char title_line[128];
            snprintf(title_line, sizeof(title_line), "%s %s", format_badge(b->format), b->name);
            reader_font_draw_utf8(title_line, 44, ry + 42, W - 44, fg, bg, fb);

            char meta[96];
            if (b->is_dir) {
                snprintf(meta, sizeof(meta), "Subdirectory  (Press OK to open)");
            } else {
                bool has_prog = false;
                int pct = calc_book_progress_pct(b, &has_prog);
                if (b->file_size >= 1024 * 1024) {
                    snprintf(
                        meta,
                        sizeof(meta),
                        "%.1f MB   %s%d%%",
                        (double)b->file_size / (1024.0 * 1024.0),
                        has_prog ? "Read: " : "New ",
                        pct
                    );
                } else {
                    snprintf(
                        meta,
                        sizeof(meta),
                        "%lu KB   %s%d%%",
                        (unsigned long)((b->file_size + 1023u) / 1024u),
                        has_prog ? "Read: " : "New ",
                        pct
                    );
                }
            }
            reader_font_draw_utf8(meta, 48, ry + 76, W - 44, sel ? 0xDD : 0x55, bg, fb);
        }
    }

    epd_draw_hline(24, H - 72, W - 48, 0x00, fb);
    const char* footer = (g_toast[0] != '\0')
                             ? g_toast
                             : (strcmp(g_cur_dir, READER_SD_MOUNT) != 0
                                    ? "UP/DN: Move   OK: Open   BACK: Up Dir   MENU: Settings"
                                    : "UP/DN: Move   OK: Open   MENU/OK(L): Menu   PWR: Sleep");
    reader_font_draw_utf8(footer, 32, H - 28, W - 32, 0x00, 0xFF, fb);
    g_toast[0] = '\0';

    reader_font_end_frame();
    reader_disp_flush(force_full);
}

static void render_reader(bool force_full) {
    reader_disp_clear_fb();
    uint8_t* fb = reader_disp_fb();
    int W = reader_disp_width();
    int H = reader_disp_height();

    char header[128];
    int toc_i = reader_txt_current_toc_index();
    const reader_toc_entry_t* toc_ent = reader_txt_toc_get(toc_i);
    if (toc_ent != NULL) {
        snprintf(header, sizeof(header), "%s  -  %s", reader_txt_book_name(), toc_ent->title);
    } else {
        snprintf(header, sizeof(header), "%s", reader_txt_book_name());
    }
    draw_top_status_bar(header);

    EpdRect body = get_reader_body_rect();
    reader_txt_render_page(body, fb);

    epd_draw_hline(24, H - 68, W - 48, 0x66, fb);
    int pct = reader_txt_progress_percent();
    reader_disp_draw_progress_bar(32, H - 46, 260, 18, pct);

    char fstr[128];
    if (g_toast[0] != '\0') {
        snprintf(fstr, sizeof(fstr), "%s", g_toast);
        g_toast[0] = '\0';
    } else {
        snprintf(
            fstr,
            sizeof(fstr),
            "P.%lu/%lu%s  (%d%%)  [%s]",
            (unsigned long)(reader_txt_current_page() + 1),
            (unsigned long)reader_txt_indexed_pages(),
            reader_txt_index_complete() ? "" : "+",
            pct,
            reader_encoding_name(reader_txt_encoding())
        );
    }

    reader_font_begin_frame();
    reader_font_draw_utf8(fstr, 310, H - 24, W - 32, 0x22, 0xFF, fb);
    reader_font_end_frame();

    reader_disp_flush(force_full);
}

static void render_cbz(bool force_full) {
    reader_disp_clear_fb();
    uint8_t* fb = reader_disp_fb();
    int W = reader_disp_width();
    int H = reader_disp_height();

    draw_top_status_bar(reader_cbz_book_name());

    EpdRect body = get_cbz_body_rect();
    if (reader_cbz_render_page(body, fb) != ESP_OK) {
        reader_font_begin_frame();
        reader_font_draw_utf8(
            "Unable to decode this image page (progressive JPEG?)",
            60,
            H / 2,
            W - 60,
            0x00,
            0xFF,
            fb
        );
        reader_font_end_frame();
    }

    epd_draw_hline(24, H - 54, W - 48, 0x66, fb);
    int pct = reader_cbz_progress_percent();
    reader_disp_draw_progress_bar(32, H - 36, 220, 14, pct);

    char fstr[128];
    snprintf(
        fstr,
        sizeof(fstr),
        "Page %lu / %lu (%d%%)   UP/DN: Page   Long: +/-10   BACK: Shelf",
        (unsigned long)(reader_cbz_current_page() + 1),
        (unsigned long)reader_cbz_total_pages(),
        pct
    );
    reader_font_begin_frame();
    reader_font_draw_utf8(fstr, 268, H - 18, W - 24, 0x22, 0xFF, fb);
    reader_font_end_frame();

    reader_disp_flush(force_full);
}

static void render_toc(bool force_full) {
    reader_disp_clear_fb();
    uint8_t* fb = reader_disp_fb();
    int W = reader_disp_width();
    int H = reader_disp_height();

    draw_top_status_bar("Table of Contents");
    reader_font_begin_frame();

    int cnt = reader_txt_toc_count();
    const int per_page = 14;
    if (cnt == 0) {
        reader_font_draw_utf8(
            "No chapter headings detected in this book.", 48, 280, W - 48, 0x00, 0xFF, fb
        );
    } else {
        int page_start = (g_toc_sel / per_page) * per_page;
        for (int i = 0; i < per_page && (page_start + i) < cnt; i++) {
            int idx = page_start + i;
            const reader_toc_entry_t* e = reader_txt_toc_get(idx);
            int ry = 100 + i * 86;
            bool sel = (idx == g_toc_sel);

            EpdRect box = { .x = 28, .y = ry, .width = W - 56, .height = 76 };
            if (sel) {
                epd_fill_rect(box, 0x11, fb);
            } else {
                epd_draw_rect(box, 0xAA, fb);
            }

            char line[96];
            snprintf(line, sizeof(line), "%d. %s", idx + 1, e->title);
            reader_font_draw_utf8(
                line, 44, ry + 50, W - 44, sel ? 0xFF : 0x00, sel ? 0x11 : 0xFF, fb
            );
        }
    }

    epd_draw_hline(24, H - 72, W - 48, 0x00, fb);
    reader_font_draw_utf8(
        "UP/DN: Chapter   OK: Jump   BACK: Return", 32, H - 28, W - 32, 0x00, 0xFF, fb
    );
    reader_font_end_frame();
    reader_disp_flush(force_full);
}

static void format_menu_row(menu_item_t item, char* out, size_t len) {
    const reader_settings_t* cfg = reader_config_get();
    switch (item) {
        case MENU_TOC:
            snprintf(
                out,
                len,
                "Chapter TOC (%d chapters)",
                reader_txt_is_open() ? reader_txt_toc_count() : 0
            );
            break;
        case MENU_SHELF_MODE:
            snprintf(
                out,
                len,
                "Bookshelf Layout:  < %s >",
                cfg->shelf_grid_mode ? "3x3 Cover Grid" : "Compact List"
            );
            break;
        case MENU_FONT_SIZE:
            snprintf(out, len, "Font Size:  < %u px >", (unsigned)cfg->font_size);
            break;
        case MENU_LINE_SPACING:
            snprintf(out, len, "Line Spacing:  < %u%% >", (unsigned)cfg->line_spacing_pct);
            break;
        case MENU_FULL_REFRESH_N:
            snprintf(
                out, len, "Auto GC16 Clear:  < every %u pages >", (unsigned)cfg->full_refresh_every
            );
            break;
        case MENU_VCOM:
            snprintf(
                out,
                len,
                "VCOM Calibration:  < -%.2f V (%u mV) >",
                cfg->vcom_mv / 1000.0,
                (unsigned)cfg->vcom_mv
            );
            break;
        case MENU_AUTO_SLEEP:
            if (cfg->auto_sleep_min == 0) {
                snprintf(out, len, "Auto Deep Sleep:  < OFF >");
            } else {
                snprintf(out, len, "Auto Deep Sleep:  < %u min >", (unsigned)cfg->auto_sleep_min);
            }
            break;
        case MENU_LED_FEEDBACK:
            snprintf(out, len, "Software LED2 (GPIO46):  < %s >", cfg->led_feedback ? "ON" : "OFF");
            break;
        case MENU_SD_SPEED:
            snprintf(
                out,
                len,
                "MicroSD Bus Speed:  < %s >",
                cfg->sd_highspeed ? "40 MHz (4-layer)" : "20 MHz (2-layer)"
            );
            break;
        case MENU_FULL_CLEAR:
            snprintf(out, len, "Run Full GC16 Screen Clear Now");
            break;
        case MENU_RESCAN_SD:
            snprintf(out, len, "Rescan MicroSD Books & Fonts");
            break;
        case MENU_WIFI_XFER:
            snprintf(
                out,
                len,
                "%s",
                reader_wifi_is_active() ? "Wi-Fi Mirror & Setup (ACTIVE - Info / Stop)"
                                        : "Wi-Fi Live Mirror / Plan-A Setup / Transfer"
            );
            break;
        case MENU_USB_MSC:
            snprintf(
                out,
                len,
                "Native USB-C U-Disk Mode (%s)",
                reader_usb_msc_is_compiled_in() ? "Ready" : "Kconfig Off"
            );
            break;
        case MENU_SD_OTA: {
            uint32_t sz = 0;
            bool has_fw = reader_ota_sd_file_exists(&sz);
            if (has_fw) {
                snprintf(out, len, "Flash SD Firmware OTA (%lu KB)", (unsigned long)(sz / 1024u));
            } else {
                snprintf(out, len, "SD Firmware OTA (Place .reader/firmware.bin)");
            }
            break;
        }
        case MENU_DIAG:
            snprintf(out, len, "Hardware Diagnostics & Button Test");
            break;
        case MENU_HOME_OR_SLEEP:
            snprintf(
                out,
                len,
                "%s",
                (g_return_view == RVIEW_READER || g_return_view == RVIEW_CBZ)
                    ? "Return to Bookshelf"
                    : "Enter Deep Sleep Now"
            );
            break;
        default:
            out[0] = '\0';
            break;
    }
}

static void render_menu(bool force_full) {
    reader_disp_clear_fb();
    uint8_t* fb = reader_disp_fb();
    int W = reader_disp_width();
    int H = reader_disp_height();

    const int per_page = 12;
    int page_idx = g_menu_sel / per_page;
    int total_pages = (MENU_ITEM_COUNT + per_page - 1) / per_page;
    int page_start = page_idx * per_page;

    char title[64];
    snprintf(title, sizeof(title), "Settings & Tools (%d/%d)", page_idx + 1, total_pages);
    draw_top_status_bar(title);
    reader_font_begin_frame();

    int start_y = 96;
    int row_h = 98;
    for (int i = 0; i < per_page && (page_start + i) < MENU_ITEM_COUNT; i++) {
        int idx = page_start + i;
        int ry = start_y + i * row_h;
        bool sel = (idx == g_menu_sel);
        EpdRect box = { .x = 32, .y = ry, .width = W - 64, .height = row_h - 12 };
        if (sel) {
            epd_fill_rect(box, 0x11, fb);
        } else {
            epd_draw_rect(box, 0x99, fb);
        }

        char row_txt[96];
        format_menu_row((menu_item_t)idx, row_txt, sizeof(row_txt));
        reader_font_draw_utf8(
            row_txt, 52, ry + 54, W - 52, sel ? 0xFF : 0x00, sel ? 0x11 : 0xFF, fb
        );
    }

    epd_draw_hline(24, H - 72, W - 48, 0x00, fb);
    const char* footer
        = (g_toast[0] != '\0') ? g_toast : "UP/DN: Move   OK/L/R: Change   BACK: Save & Return";
    reader_font_draw_utf8(footer, 32, H - 28, W - 32, 0x00, 0xFF, fb);
    g_toast[0] = '\0';

    reader_font_end_frame();
    reader_disp_flush(force_full);
}

static void render_wifi_view(bool force_full) {
    reader_disp_clear_fb();
    uint8_t* fb = reader_disp_fb();
    int W = reader_disp_width();
    int H = reader_disp_height();

    draw_top_status_bar("Wi-Fi Live Mirror / Plan-A Setup / Transfer");
    reader_font_begin_frame();

    reader_wifi_status_t st;
    reader_wifi_get_status(&st);

    EpdRect card = { .x = 40, .y = 110, .width = W - 80, .height = 760 };
    reader_disp_draw_thick_rect(card, 2, 0x00);

    char lines[9][128];
    snprintf(
        lines[0],
        sizeof(lines[0]),
        "1. Direct SoftAP:  %s   (Pass: %s)",
        st.ap_ssid,
        st.ap_pass[0] ? st.ap_pass : "Open"
    );
    snprintf(lines[1], sizeof(lines[1]), "   Phone Portal:  http://%s/", st.ap_ip);
    snprintf(
        lines[2],
        sizeof(lines[2]),
        "2. Router STA:  %s",
        st.sta_connected ? st.sta_ssid : "(Not set - scan & setup in phone browser)"
    );
    snprintf(
        lines[3],
        sizeof(lines[3]),
        "   LAN Portal:  %s%s%s",
        st.sta_connected ? "http://" : "-",
        st.sta_connected ? st.sta_ip : "",
        st.sta_connected ? "/" : ""
    );
    snprintf(
        lines[4],
        sizeof(lines[4]),
        "3. PCF8563T RTC:  %s",
        st.ntp_synced ? "Synced OK" : "Use Browser 'Sync Clock' or STA NTP"
    );
    snprintf(
        lines[5],
        sizeof(lines[5]),
        "4. Uploads: %d   |   Status: %.45s",
        st.upload_count,
        st.last_action
    );
    snprintf(
        lines[6], sizeof(lines[6]), "Phone Browser Features: Live Screen Mirror + Virtual Remote"
    );
    snprintf(
        lines[7], sizeof(lines[7]), "   + PNG Screenshot + Plan-A Wi-Fi Scan + Books + Web OTA"
    );
    snprintf(lines[8], sizeof(lines[8]), "Tip: Press OK to browse books WITH Live Mirror active!");

    for (int i = 0; i < 9; i++) {
        reader_font_draw_utf8(lines[i], 68, 178 + i * 74, W - 68, 0x00, 0xFF, fb);
    }

    epd_draw_hline(24, H - 72, W - 48, 0x00, fb);
    reader_font_draw_utf8(
        "OK: Keep Wi-Fi Mirror & Browse   |   BACK: Stop Wi-Fi Radio",
        32,
        H - 28,
        W - 32,
        0x00,
        0xFF,
        fb
    );
    reader_font_end_frame();
    reader_disp_flush(force_full);
}

static void render_usb_view(bool force_full) {
    reader_disp_clear_fb();
    uint8_t* fb = reader_disp_fb();
    int W = reader_disp_width();
    int H = reader_disp_height();

    draw_top_status_bar("Native USB-C U-Disk Mode");
    reader_font_begin_frame();

    EpdRect card = { .x = 48, .y = 200, .width = W - 96, .height = 520 };
    reader_disp_draw_thick_rect(card, 3, 0x00);

    reader_font_draw_utf8("USB-C Mass Storage Active (GPIO19/20)", 84, 310, W - 84, 0x00, 0xFF, fb);
    reader_font_draw_utf8(
        "1. Connect USB-C cable to your computer.", 84, 410, W - 84, 0x22, 0xFF, fb
    );
    reader_font_draw_utf8(
        "2. Copy .txt / .md / .epub / .cbz or .reader/fonts/*.rbf files.",
        84,
        480,
        W - 84,
        0x22,
        0xFF,
        fb
    );
    reader_font_draw_utf8(
        "3. Safely Eject the drive on your PC before pressing BACK.",
        84,
        550,
        W - 84,
        0x22,
        0xFF,
        fb
    );

    epd_draw_hline(24, H - 72, W - 48, 0x00, fb);
    reader_font_draw_utf8(
        "BACK: Disconnect USB-C U-Disk & Return to Bookshelf", 32, H - 28, W - 32, 0x00, 0xFF, fb
    );
    reader_font_end_frame();
    reader_disp_flush(force_full);
}

static void render_diag(bool force_full) {
    reader_disp_clear_fb();
    uint8_t* fb = reader_disp_fb();
    int W = reader_disp_width();
    int H = reader_disp_height();

    draw_top_status_bar("Hardware Diagnostics (Reader V1 Rev 1.1)");
    reader_font_begin_frame();

    const reader_settings_t* cfg = reader_config_get();
    reader_font_metrics_t fm;
    reader_font_get_metrics(&fm);

    struct tm now = { 0 };
    bool rtc_ok = (reader_v1_rtc_get_time(&now) == ESP_OK);

    char card_name[16] = "N/A";
    uint32_t card_mb = 0;
    int card_khz = 0;
    bool has_card_info
        = reader_storage_get_card_info(card_name, sizeof(card_name), &card_mb, &card_khz);

    char lines[10][128];
    snprintf(
        lines[0],
        sizeof(lines[0]),
        "Display: ED060KC1/KD1  %dx%d  VCOM=-%.2fV  Temp=%dC",
        W,
        H,
        cfg->vcom_mv / 1000.0,
        reader_disp_last_temp_c()
    );
    snprintf(
        lines[1],
        sizeof(lines[1]),
        "Battery: %d mV (%d%%)   Charge: %s",
        reader_power_get_battery_mv(),
        reader_power_get_battery_pct(),
        reader_power_get_charge_state() == READER_CHARGE_CHARGING
            ? "Charging (LED1 Red)"
            : (reader_power_get_charge_state() == READER_CHARGE_FULL ? "Full (LED1 Green)"
                                                                     : "Discharging")
    );
    if (rtc_ok) {
        snprintf(
            lines[2],
            sizeof(lines[2]),
            "RTC U7 (PCF8563T@0x51): %04d-%02d-%02d %02d:%02d:%02d",
            now.tm_year + 1900,
            now.tm_mon + 1,
            now.tm_mday,
            now.tm_hour,
            now.tm_min,
            now.tm_sec
        );
    } else {
        snprintf(lines[2], sizeof(lines[2]), "RTC U7 (PCF8563T@0x51): VL=1 (Time not set)");
    }
    snprintf(
        lines[3],
        sizeof(lines[3]),
        "MicroSD: %s  |  Power: %s  |  %s (%lu MB @ %d kHz)",
        reader_v1_sd_is_inserted() ? "Inserted" : "Empty",
        reader_storage_is_mounted() ? "3.3V_SD ON" : "3.3V_SD OFF (Q2)",
        has_card_info ? card_name : "N/A",
        (unsigned long)card_mb,
        card_khz
    );
    snprintf(
        lines[4],
        sizeof(lines[4]),
        "Font: %s (%lu glyphs, h=%dpx)",
        reader_font_active_name(),
        (unsigned long)fm.glyph_count,
        fm.pixel_height
    );
    snprintf(
        lines[5],
        sizeof(lines[5]),
        "Memory: PSRAM Free=%lu KB  |  Internal Free=%lu KB",
        (unsigned long)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024u),
        (unsigned long)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024u)
    );
    snprintf(
        lines[6],
        sizeof(lines[6]),
        "Refresh Counter: %d / %u (auto GC16)",
        reader_disp_partial_count(),
        (unsigned)cfg->full_refresh_every
    );
    snprintf(
        lines[7], sizeof(lines[7]), "I2C Bus (GPIO39/40 400kHz): U3@0x68 U7@0x51 U2@0x20 U13@0x21"
    );
    snprintf(lines[8], sizeof(lines[8]), "Last Button Event: %s", g_diag_last_key);
    snprintf(
        lines[9],
        sizeof(lines[9]),
        "Raw Plan-C Mask: 0x%03X  (bits 0..8=U13, bit 9=GPIO21)",
        (unsigned)g_diag_last_mask
    );

    for (int i = 0; i < 10; i++) {
        reader_font_draw_utf8(lines[i], 36, 140 + i * 96, W - 36, 0x00, 0xFF, fb);
    }

    epd_draw_hline(24, H - 72, W - 48, 0x00, fb);
    reader_font_draw_utf8(
        "Press any key to test U13/GPIO21   |   Hold BACK to exit Diagnostics",
        32,
        H - 28,
        W - 32,
        0x00,
        0xFF,
        fb
    );
    reader_font_end_frame();
    reader_disp_flush(force_full);
}

static void render_current_view(bool force_full) {
    reader_disp_lock();
    switch (g_view) {
        case RVIEW_READER:
            render_reader(force_full);
            break;
        case RVIEW_CBZ:
            render_cbz(force_full);
            break;
        case RVIEW_TOC:
            render_toc(force_full);
            break;
        case RVIEW_MENU:
            render_menu(force_full);
            break;
        case RVIEW_DIAG:
            render_diag(force_full);
            break;
        case RVIEW_WIFI:
            render_wifi_view(force_full);
            break;
        case RVIEW_USB:
            render_usb_view(force_full);
            break;
        default:
            render_bookshelf(force_full);
            break;
    }
    reader_disp_unlock();
}

/* ============================================================================
 * Helpers & Book / Directory Openers
 * ============================================================================ */

static void rescan_bookshelf(void) {
    g_book_count = reader_storage_scan_books(g_cur_dir, g_books, READER_MAX_BOOKS);
    if (g_book_sel >= g_book_count) {
        g_book_sel = (g_book_count > 0) ? (g_book_count - 1) : 0;
    }
}

static bool is_cbz_or_image_path(const char* path) {
    const char* dot = strrchr(path, '.');
    if (dot == NULL) {
        return false;
    }
    return strcasecmp(dot, ".cbz") == 0 || strcasecmp(dot, ".jpg") == 0
           || strcasecmp(dot, ".jpeg") == 0 || strcasecmp(dot, ".png") == 0
           || strcasecmp(dot, ".bmp") == 0;
}

static bool open_book_by_path(
    const char* path, uint32_t resume_offset, uint32_t resume_page, bool show_loading
) {
    if (path == NULL || path[0] == '\0') {
        return false;
    }

    if (is_cbz_or_image_path(path)) {
        if (reader_cbz_open(path, resume_page) == ESP_OK) {
            g_view = RVIEW_CBZ;
            reader_cbz_save_state();
            return true;
        }
        return false;
    }

    const char* dot = strrchr(path, '.');
    if (dot != NULL && strcasecmp(dot, ".epub") == 0) {
        if (show_loading) {
            show_notice_banner("Opening EPUB...", "Extracting chapters & building index");
        }
        char utxt[READER_PATH_MAX];
        char title[READER_NAME_MAX];
        if (reader_epub_prepare_cache(path, utxt, sizeof(utxt), title, sizeof(title)) != ESP_OK) {
            return false;
        }
        if (reader_txt_open_ex(utxt, path, title, resume_offset, get_reader_body_rect())
            == ESP_OK) {
            g_view = RVIEW_READER;
            reader_txt_save_state();
            return true;
        }
        return false;
    }

    if (reader_txt_open(path, resume_offset, get_reader_body_rect()) == ESP_OK) {
        g_view = RVIEW_READER;
        reader_txt_save_state();
        return true;
    }
    return false;
}

static void save_active_book_state(void) {
    if (reader_txt_is_open()) {
        reader_txt_save_state();
    }
    if (reader_cbz_is_open()) {
        reader_cbz_save_state();
    }
}

static void close_active_book(void) {
    if (reader_txt_is_open()) {
        reader_txt_close();
    }
    if (reader_cbz_is_open()) {
        reader_cbz_close();
    }
    reader_config_set_resume(false, NULL, 0, 0);
}

static void open_selected_item(void) {
    if (g_book_count <= 0 || g_book_sel < 0 || g_book_sel >= g_book_count) {
        return;
    }
    const reader_book_info_t* b = &g_books[g_book_sel];

    if (b->is_dir) {
        snprintf(g_cur_dir, sizeof(g_cur_dir), "%s", b->path);
        g_book_sel = 0;
        rescan_bookshelf();
        render_bookshelf(false);
        return;
    }

    if (b->format == RBOOK_PDF) {
        snprintf(g_toast, sizeof(g_toast), "Use tools/pdf_to_cbz.py to convert PDF -> CBZ");
        render_bookshelf(false);
        return;
    }

    reader_book_progress_t prog;
    bool has = reader_config_load_progress(b->path, &prog);
    uint32_t resume_off = has ? prog.byte_offset : 0;
    uint32_t resume_pg = has ? prog.page_index : 0;

    if (open_book_by_path(b->path, resume_off, resume_pg, b->format == RBOOK_EPUB)) {
        render_current_view(true);
    } else {
        snprintf(g_toast, sizeof(g_toast), "Failed to open %.48s", b->name);
        render_bookshelf(false);
    }
}

static void cycle_u16(uint16_t* val, const uint16_t* arr, size_t n, int delta) {
    size_t idx = 0;
    for (size_t i = 0; i < n; i++) {
        if (arr[i] == *val) {
            idx = i;
            break;
        }
    }
    idx = (idx + n + (size_t)(delta >= 0 ? 1 : -1)) % n;
    *val = arr[idx];
}

static void cycle_u8(uint8_t* val, const uint8_t* arr, size_t n, int delta) {
    size_t idx = 0;
    for (size_t i = 0; i < n; i++) {
        if (arr[i] == *val) {
            idx = i;
            break;
        }
    }
    idx = (idx + n + (size_t)(delta >= 0 ? 1 : -1)) % n;
    *val = arr[idx];
}

static void apply_menu_action(int delta) {
    reader_settings_t* cfg = reader_config_mut();
    bool need_relayout = false;
    bool need_font_reload = false;

    switch ((menu_item_t)g_menu_sel) {
        case MENU_TOC:
            if (reader_txt_is_open()) {
                g_toc_sel = reader_txt_current_toc_index();
                if (g_toc_sel < 0) {
                    g_toc_sel = 0;
                }
                g_view = RVIEW_TOC;
                render_toc(false);
                return;
            }
            break;
        case MENU_SHELF_MODE:
            cfg->shelf_grid_mode = cfg->shelf_grid_mode ? 0 : 1;
            break;
        case MENU_FONT_SIZE:
            cycle_u16(
                &cfg->font_size, FONT_SIZES, sizeof(FONT_SIZES) / sizeof(FONT_SIZES[0]), delta
            );
            need_font_reload = true;
            need_relayout = true;
            break;
        case MENU_LINE_SPACING:
            cycle_u16(
                &cfg->line_spacing_pct,
                LINE_SPACINGS,
                sizeof(LINE_SPACINGS) / sizeof(LINE_SPACINGS[0]),
                delta
            );
            need_relayout = true;
            break;
        case MENU_FULL_REFRESH_N:
            cycle_u8(
                &cfg->full_refresh_every,
                REFRESH_COUNTS,
                sizeof(REFRESH_COUNTS) / sizeof(REFRESH_COUNTS[0]),
                delta
            );
            break;
        case MENU_VCOM: {
            int next = (int)cfg->vcom_mv + (delta >= 0 ? 20 : -20);
            if (next < READER_VCOM_MIN_MV) {
                next = READER_VCOM_MAX_MV;
            }
            if (next > READER_VCOM_MAX_MV) {
                next = READER_VCOM_MIN_MV;
            }
            cfg->vcom_mv = (uint16_t)next;
            reader_disp_apply_settings();
            break;
        }
        case MENU_AUTO_SLEEP:
            cycle_u8(
                &cfg->auto_sleep_min, SLEEP_MINS, sizeof(SLEEP_MINS) / sizeof(SLEEP_MINS[0]), delta
            );
            break;
        case MENU_LED_FEEDBACK:
            cfg->led_feedback = cfg->led_feedback ? 0 : 1;
            break;
        case MENU_SD_SPEED:
            cfg->sd_highspeed = cfg->sd_highspeed ? 0 : 1;
            reader_storage_force_unmount();
            break;
        case MENU_FULL_CLEAR:
            g_view = g_return_view;
            render_current_view(true);
            return;
        case MENU_RESCAN_SD:
            reader_font_load(cfg->font_size);
            rescan_bookshelf();
            snprintf(g_toast, sizeof(g_toast), "Rescanned (%d items)", g_book_count);
            g_view = RVIEW_BOOKSHELF;
            render_bookshelf(false);
            return;
        case MENU_WIFI_XFER:
            save_active_book_state();
            if (!reader_wifi_is_active()) {
                show_notice_banner(
                    "Starting Wi-Fi Mirror & Portal...", "AP: EPDiy-Reader-V1 (192.168.4.1)"
                );
                if (reader_wifi_start() != ESP_OK) {
                    snprintf(g_toast, sizeof(g_toast), "Failed to start Wi-Fi");
                    render_menu(false);
                    return;
                }
            }
            g_view = RVIEW_WIFI;
            render_current_view(false);
            return;
        case MENU_USB_MSC: {
            close_active_book();
            esp_err_t err = reader_usb_msc_start();
            if (err == ESP_OK) {
                g_view = RVIEW_USB;
                render_usb_view(false);
            } else if (err == ESP_ERR_NOT_SUPPORTED) {
                snprintf(
                    g_toast, sizeof(g_toast), "Enable CONFIG_READER_ENABLE_USB_MSC in menuconfig"
                );
                render_menu(false);
            } else {
                snprintf(g_toast, sizeof(g_toast), "USB MSC failed (insert MicroSD first)");
                render_menu(false);
            }
            return;
        }
        case MENU_SD_OTA: {
            uint32_t sz = 0;
            if (!reader_ota_sd_file_exists(&sz)) {
                snprintf(g_toast, sizeof(g_toast), "Not found: /sdcard/.reader/firmware.bin");
                render_menu(false);
                return;
            }
            show_notice_banner("Flashing SD Firmware OTA...", "Do NOT power off or remove MicroSD");
            if (reader_ota_from_sdcard() == ESP_OK) {
                show_notice_banner("OTA Update Complete!", "Rebooting into new firmware...");
                vTaskDelay(pdMS_TO_TICKS(1000));
                esp_restart();
            } else {
                snprintf(g_toast, sizeof(g_toast), "SD OTA failed (invalid firmware.bin)");
                render_menu(false);
            }
            return;
        }
        case MENU_DIAG:
            g_view = RVIEW_DIAG;
            render_diag(false);
            return;
        case MENU_HOME_OR_SLEEP:
            if (g_return_view == RVIEW_READER || g_return_view == RVIEW_CBZ) {
                close_active_book();
                g_view = RVIEW_BOOKSHELF;
                render_bookshelf(false);
            } else {
                reader_ui_show_sleep_screen("Standby (Press PWR to wake)");
                reader_power_enter_deep_sleep(false);
            }
            return;
        default:
            break;
    }

    reader_config_save();
    if (need_font_reload) {
        reader_font_load(cfg->font_size);
    }
    if (need_relayout && reader_txt_is_open()) {
        reader_txt_relayout(get_reader_body_rect());
    }
    render_menu(false);
}

/* ============================================================================
 * Per-View Key Dispatchers
 * ============================================================================ */

static void go_parent_dir(void) {
    if (strcmp(g_cur_dir, READER_SD_MOUNT) == 0) {
        return;
    }
    char* slash = strrchr(g_cur_dir, '/');
    if (slash != NULL && slash > g_cur_dir) {
        *slash = '\0';
        if (strlen(g_cur_dir) < strlen(READER_SD_MOUNT)) {
            snprintf(g_cur_dir, sizeof(g_cur_dir), "%s", READER_SD_MOUNT);
        }
    } else {
        snprintf(g_cur_dir, sizeof(g_cur_dir), "%s", READER_SD_MOUNT);
    }
    g_book_sel = 0;
    rescan_bookshelf();
    render_bookshelf(false);
}

static void handle_key_bookshelf(reader_key_action_t act, reader_key_press_t press) {
    int per_page = reader_config_get()->shelf_grid_mode ? 9 : 12;

    if (act == RKEY_UP || act == RKEY_LEFT) {
        if (g_book_count > 0) {
            int step = (act == RKEY_LEFT) ? per_page : 1;
            g_book_sel = (g_book_sel - step + g_book_count * per_page) % g_book_count;
            render_bookshelf(false);
        }
    } else if (act == RKEY_DOWN || act == RKEY_RIGHT) {
        if (g_book_count > 0) {
            int step = (act == RKEY_RIGHT) ? per_page : 1;
            g_book_sel = (g_book_sel + step) % g_book_count;
            render_bookshelf(false);
        }
    } else if (act == RKEY_OK) {
        if (press == RPRESS_LONG) {
            g_return_view = RVIEW_BOOKSHELF;
            g_view = RVIEW_MENU;
            render_menu(false);
        } else {
            open_selected_item();
        }
    } else if (act == RKEY_BACK) {
        if (press == RPRESS_LONG) {
            render_bookshelf(true);
        } else if (strcmp(g_cur_dir, READER_SD_MOUNT) != 0) {
            go_parent_dir();
        }
    } else if (act == RKEY_MENU) {
        g_return_view = RVIEW_BOOKSHELF;
        g_view = RVIEW_MENU;
        render_menu(false);
    } else if (act == RKEY_AUX2) {
        render_bookshelf(true);
    } else if (act == RKEY_AUX1) {
        // Quick toggle 3x3 Cover Grid <-> Compact List
        reader_settings_t* cfg = reader_config_mut();
        cfg->shelf_grid_mode = cfg->shelf_grid_mode ? 0 : 1;
        reader_config_save();
        render_bookshelf(false);
    }
}

static void handle_key_reader(reader_key_action_t act, reader_key_press_t press) {
    EpdRect body = get_reader_body_rect();
    if (act == RKEY_DOWN || act == RKEY_RIGHT || (act == RKEY_OK && press == RPRESS_SHORT)) {
        if (press == RPRESS_LONG && (act == RKEY_DOWN || act == RKEY_RIGHT)) {
            if (reader_txt_next_chapter(body)) {
                render_reader(false);
            }
        } else if (press == RPRESS_SHORT) {
            if (reader_txt_next_page(body)) {
                reader_config_set_resume(
                    true,
                    reader_txt_book_path(),
                    reader_txt_current_offset(),
                    reader_txt_current_page()
                );
                render_reader(false);
            } else {
                snprintf(g_toast, sizeof(g_toast), "Reached end of book");
                render_reader(false);
            }
        }
    } else if (act == RKEY_UP || act == RKEY_LEFT) {
        if (press == RPRESS_LONG) {
            if (reader_txt_prev_chapter(body)) {
                render_reader(false);
            }
        } else if (press == RPRESS_SHORT) {
            if (reader_txt_prev_page(body)) {
                reader_config_set_resume(
                    true,
                    reader_txt_book_path(),
                    reader_txt_current_offset(),
                    reader_txt_current_page()
                );
                render_reader(false);
            }
        }
    } else if (act == RKEY_MENU || (act == RKEY_OK && press == RPRESS_LONG)) {
        g_return_view = RVIEW_READER;
        g_view = RVIEW_MENU;
        render_menu(false);
    } else if (act == RKEY_AUX1) {
        g_toc_sel = reader_txt_current_toc_index();
        if (g_toc_sel < 0) {
            g_toc_sel = 0;
        }
        g_view = RVIEW_TOC;
        render_toc(false);
    } else if (act == RKEY_AUX2 || (act == RKEY_BACK && press == RPRESS_LONG)) {
        render_reader(true);
    } else if (act == RKEY_BACK && press == RPRESS_SHORT) {
        close_active_book();
        g_view = RVIEW_BOOKSHELF;
        render_bookshelf(false);
    }
}

static void handle_key_cbz(reader_key_action_t act, reader_key_press_t press) {
    if (act == RKEY_DOWN || act == RKEY_RIGHT || (act == RKEY_OK && press == RPRESS_SHORT)) {
        int step = (press == RPRESS_LONG && (act == RKEY_DOWN || act == RKEY_RIGHT)) ? 10 : 1;
        if (reader_cbz_next_page(step)) {
            reader_cbz_save_state();
            render_cbz(false);
        }
    } else if (act == RKEY_UP || act == RKEY_LEFT) {
        int step = (press == RPRESS_LONG) ? 10 : 1;
        if (reader_cbz_prev_page(step)) {
            reader_cbz_save_state();
            render_cbz(false);
        }
    } else if (act == RKEY_MENU || (act == RKEY_OK && press == RPRESS_LONG)) {
        g_return_view = RVIEW_CBZ;
        g_view = RVIEW_MENU;
        render_menu(false);
    } else if (act == RKEY_AUX2 || (act == RKEY_BACK && press == RPRESS_LONG)) {
        render_cbz(true);
    } else if (act == RKEY_BACK && press == RPRESS_SHORT) {
        close_active_book();
        g_view = RVIEW_BOOKSHELF;
        render_bookshelf(false);
    }
}

static void handle_key_toc(reader_key_action_t act, reader_key_press_t press) {
    (void)press;
    int cnt = reader_txt_toc_count();
    if (act == RKEY_UP || act == RKEY_LEFT) {
        if (cnt > 0) {
            int step = (act == RKEY_LEFT) ? 14 : 1;
            g_toc_sel = (g_toc_sel - step + cnt * 14) % cnt;
            render_toc(false);
        }
    } else if (act == RKEY_DOWN || act == RKEY_RIGHT) {
        if (cnt > 0) {
            int step = (act == RKEY_RIGHT) ? 14 : 1;
            g_toc_sel = (g_toc_sel + step) % cnt;
            render_toc(false);
        }
    } else if (act == RKEY_OK && cnt > 0) {
        const reader_toc_entry_t* e = reader_txt_toc_get(g_toc_sel);
        if (e != NULL) {
            reader_txt_goto_offset(e->byte_offset, get_reader_body_rect());
            reader_txt_save_state();
        }
        g_view = RVIEW_READER;
        render_reader(false);
    } else if (act == RKEY_BACK || act == RKEY_MENU) {
        g_view = RVIEW_READER;
        render_reader(false);
    }
}

static void handle_key_menu(reader_key_action_t act, reader_key_press_t press) {
    (void)press;
    if (act == RKEY_UP) {
        g_menu_sel = (g_menu_sel - 1 + MENU_ITEM_COUNT) % MENU_ITEM_COUNT;
        render_menu(false);
    } else if (act == RKEY_DOWN) {
        g_menu_sel = (g_menu_sel + 1) % MENU_ITEM_COUNT;
        render_menu(false);
    } else if (act == RKEY_OK || act == RKEY_RIGHT) {
        apply_menu_action(+1);
    } else if (act == RKEY_LEFT) {
        apply_menu_action(-1);
    } else if (act == RKEY_BACK || act == RKEY_MENU) {
        reader_config_save();
        g_view = g_return_view;
        render_current_view(false);
    }
}

/* ============================================================================
 * Public UI Entrypoints
 * ============================================================================ */

esp_err_t reader_ui_init(void) {
    if (g_books == NULL) {
        g_books = (reader_book_info_t*)heap_caps_calloc(
            READER_MAX_BOOKS, sizeof(reader_book_info_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
        if (g_books == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (g_cover_buf == NULL) {
        g_cover_buf = (uint8_t*)heap_caps_malloc(
            READER_COVER_4BPP_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
    }

    snprintf(g_cur_dir, sizeof(g_cur_dir), "%s", READER_SD_MOUNT);
    rescan_bookshelf();

    const reader_resume_state_t* res = reader_config_get_resume();
    if (res->active_reading && res->last_book_path[0] != '\0') {
        if (open_book_by_path(res->last_book_path, res->last_offset, res->last_page, false)) {
            ESP_LOGI(TAG, "Resumed last book: %s", res->last_book_path);
            render_current_view(true);
            return ESP_OK;
        }
    }

    g_view = RVIEW_BOOKSHELF;
    render_bookshelf(true);
    return ESP_OK;
}

void reader_ui_show_sleep_screen(const char* reason) {
    reader_disp_lock();
    reader_disp_clear_fb();
    uint8_t* fb = reader_disp_fb();
    int W = reader_disp_width();
    int H = reader_disp_height();

    EpdRect frame = { .x = 60, .y = 140, .width = W - 120, .height = H - 280 };
    reader_disp_draw_thick_rect(frame, 3, 0x00);

    reader_font_begin_frame();
    reader_font_draw_utf8("EPDiy-Reader V1", 120, 340, W - 120, 0x00, 0xFF, fb);

    if (reader_txt_is_open()) {
        char info[128];
        snprintf(
            info,
            sizeof(info),
            "Reading: %s (%d%%)",
            reader_txt_book_name(),
            reader_txt_progress_percent()
        );
        reader_font_draw_utf8(info, 120, 440, W - 120, 0x22, 0xFF, fb);
    } else if (reader_cbz_is_open()) {
        char info[128];
        snprintf(
            info,
            sizeof(info),
            "Reading: %s (%lu/%lu)",
            reader_cbz_book_name(),
            (unsigned long)(reader_cbz_current_page() + 1),
            (unsigned long)reader_cbz_total_pages()
        );
        reader_font_draw_utf8(info, 120, 440, W - 120, 0x22, 0xFF, fb);
    }

    char status[128];
    char clk[16];
    format_clock(clk, sizeof(clk));
    snprintf(
        status,
        sizeof(status),
        "%s   |   Battery %d%% (%d mV)",
        clk,
        reader_power_get_battery_pct(),
        reader_power_get_battery_mv()
    );
    reader_font_draw_utf8(status, 120, 560, W - 120, 0x33, 0xFF, fb);

    reader_font_draw_utf8(
        reason ? reason : "Sleeping... Press PWR (GPIO21) to wake",
        120,
        H - 260,
        W - 120,
        0x00,
        0xFF,
        fb
    );
    reader_font_end_frame();

    reader_disp_flush(true);
    reader_disp_unlock();
}

void reader_ui_handle_event(const reader_event_t* ev) {
    if (ev == NULL) {
        return;
    }

    bool wifi_on = reader_wifi_is_active();
    bool transfer_busy = (g_view == RVIEW_WIFI || g_view == RVIEW_USB || wifi_on);

    switch (ev->type) {
        case REVT_IDLE_SD_OFF:
            if (g_view == RVIEW_USB) {
                break;
            }
            save_active_book_state();
            reader_storage_power_down_if_idle();
            break;

        case REVT_AUTO_SLEEP:
            if (transfer_busy) {
                break;
            }
            save_active_book_state();
            reader_ui_show_sleep_screen("Auto Sleep - Press PWR to resume");
            reader_power_enter_deep_sleep(false);
            break;

        case REVT_BATTERY_LOW:
            if (wifi_on) {
                reader_wifi_stop();
            }
            if (g_view == RVIEW_USB) {
                reader_usb_msc_stop();
            }
            save_active_book_state();
            reader_ui_show_sleep_screen("Battery Low (<3.35V) - Please Charge");
            reader_power_enter_deep_sleep(false);
            break;

        case REVT_SD_CHANGED:
            reader_power_notify_activity();
            if (g_view == RVIEW_USB) {
                reader_usb_msc_stop();
                g_view = RVIEW_BOOKSHELF;
            }
            snprintf(g_cur_dir, sizeof(g_cur_dir), "%s", READER_SD_MOUNT);
            if (ev->data.sd_inserted) {
                reader_font_load(reader_config_get()->font_size);
                rescan_bookshelf();
                snprintf(g_toast, sizeof(g_toast), "MicroSD inserted (%d items)", g_book_count);
            } else {
                close_active_book();
                reader_storage_force_unmount();
                g_book_count = 0;
                g_view = RVIEW_BOOKSHELF;
                snprintf(g_toast, sizeof(g_toast), "MicroSD removed");
            }
            render_current_view(false);
            break;

        case REVT_CHARGE_CHANGED:
            reader_power_notify_activity();
            render_current_view(false);
            break;

        case REVT_KEY: {
            reader_power_notify_activity();
            reader_key_action_t act = ev->data.key.action;
            reader_key_press_t press = ev->data.key.press;

            if (g_view == RVIEW_WIFI) {
                if (act == RKEY_OK) {
                    // Keep Wi-Fi + Live Screen Mirroring running in background while browsing!
                    reader_font_load(reader_config_get()->font_size);
                    rescan_bookshelf();
                    snprintf(g_toast, sizeof(g_toast), "Wi-Fi Live Mirror active in background");
                    g_view = RVIEW_BOOKSHELF;
                    render_current_view(false);
                } else if (act == RKEY_BACK || act == RKEY_PWR) {
                    reader_wifi_stop();
                    reader_font_load(reader_config_get()->font_size);
                    rescan_bookshelf();
                    if (act == RKEY_PWR) {
                        reader_ui_show_sleep_screen("Sleeping... Press PWR to resume");
                        reader_power_enter_deep_sleep(false);
                        break;
                    }
                    snprintf(g_toast, sizeof(g_toast), "Wi-Fi stopped (%d items)", g_book_count);
                    g_view = RVIEW_BOOKSHELF;
                    render_current_view(false);
                } else if (act == RKEY_MENU || act == RKEY_UP || act == RKEY_DOWN) {
                    render_current_view(false);
                }
                break;
            }

            if (g_view == RVIEW_USB) {
                if (act == RKEY_BACK || act == RKEY_MENU || act == RKEY_PWR) {
                    reader_usb_msc_stop();
                    reader_font_load(reader_config_get()->font_size);
                    rescan_bookshelf();
                    if (act == RKEY_PWR) {
                        reader_ui_show_sleep_screen("Sleeping... Press PWR to resume");
                        reader_power_enter_deep_sleep(false);
                        break;
                    }
                    snprintf(g_toast, sizeof(g_toast), "USB-C ejected (%d items)", g_book_count);
                    g_view = RVIEW_BOOKSHELF;
                    render_bookshelf(false);
                }
                break;
            }

            if (g_view == RVIEW_DIAG) {
                snprintf(
                    g_diag_last_key,
                    sizeof(g_diag_last_key),
                    "%s (%s)",
                    key_name(act),
                    press_name(press)
                );
                g_diag_last_mask = ev->data.key.raw_mask;
                if (act == RKEY_BACK && press == RPRESS_LONG) {
                    g_view = g_return_view;
                    render_current_view(false);
                } else {
                    render_diag(false);
                }
                break;
            }

            if (act == RKEY_PWR) {
                if (wifi_on) {
                    reader_wifi_stop();
                }
                save_active_book_state();
                reader_ui_show_sleep_screen("Sleeping... Press PWR to resume");
                reader_power_enter_deep_sleep(false);
                break;
            }

            if (g_view == RVIEW_BOOKSHELF) {
                handle_key_bookshelf(act, press);
            } else if (g_view == RVIEW_READER) {
                handle_key_reader(act, press);
            } else if (g_view == RVIEW_CBZ) {
                handle_key_cbz(act, press);
            } else if (g_view == RVIEW_TOC) {
                handle_key_toc(act, press);
            } else if (g_view == RVIEW_MENU) {
                handle_key_menu(act, press);
            }
            break;
        }

        default:
            break;
    }
}
