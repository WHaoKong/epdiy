/**
 * @file reader_epub.c
 * @brief Streaming EPUB -> cached UTF-8 extractor (container.xml + OPF manifest/spine + XHTML).
 */

#include "reader_epub.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include <esp_heap_caps.h>
#include <esp_log.h>

#include "reader_storage.h"
#include "reader_types.h"
#include "reader_zip.h"

static const char* TAG = "reader_epub";

#define EPUB_MAX_ITEMS 512
#define EPUB_ID_MAX 64
#define EPUB_HREF_MAX 128

typedef struct __attribute__((packed)) {
    char magic[4];  // "EPM1"
    uint32_t version;
    uint32_t epub_size;
    char title[READER_NAME_MAX];
} epub_meta_t;

typedef struct {
    char id[EPUB_ID_MAX];
    char href[EPUB_HREF_MAX];
} opf_item_t;

/* ============================================================================
 * Minimal XML/HTML Helpers (Zero External Dependencies)
 * ============================================================================ */

static int hex_val(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

static void url_decode_into(const char* src, char* dst, size_t dst_len) {
    size_t w = 0;
    for (size_t i = 0; src[i] != '\0' && w + 1 < dst_len; i++) {
        if (src[i] == '%' && src[i + 1] != '\0' && src[i + 2] != '\0') {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[w++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        dst[w++] = src[i];
    }
    dst[w] = '\0';
}

static size_t encode_utf8(uint32_t cp, char* dst) {
    if (cp < 0x80) {
        dst[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        dst[0] = (char)(0xC0 | (cp >> 6));
        dst[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        dst[0] = (char)(0xE0 | (cp >> 12));
        dst[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cp <= 0x10FFFF) {
        dst[0] = (char)(0xF0 | (cp >> 18));
        dst[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        dst[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return 0;
}

static bool extract_xml_attr(
    const char* tag_start, const char* tag_end, const char* attr, char* out, size_t out_len
) {
    size_t alen = strlen(attr);
    const char* p = tag_start;
    while (p < tag_end) {
        if ((size_t)(tag_end - p) > alen + 2 && strncasecmp(p, attr, alen) == 0
            && (p == tag_start || isspace((unsigned char)p[-1]))) {
            const char* q = p + alen;
            while (q < tag_end && isspace((unsigned char)*q)) {
                q++;
            }
            if (q < tag_end && *q == '=') {
                q++;
                while (q < tag_end && isspace((unsigned char)*q)) {
                    q++;
                }
                if (q < tag_end && (*q == '"' || *q == '\'')) {
                    char quote = *q++;
                    const char* v_start = q;
                    while (q < tag_end && *q != quote) {
                        q++;
                    }
                    size_t vlen = (size_t)(q - v_start);
                    if (vlen >= out_len) {
                        vlen = out_len - 1;
                    }
                    memcpy(out, v_start, vlen);
                    out[vlen] = '\0';
                    return true;
                }
            }
        }
        p++;
    }
    return false;
}

static size_t decode_html_entity(const char* src, size_t rem, char* utf8_out, size_t* out_bytes) {
    *out_bytes = 0;
    if (rem < 3 || src[0] != '&') {
        return 0;
    }
    size_t semi = 1;
    while (semi < rem && semi < 12 && src[semi] != ';' && src[semi] != '&' && src[semi] != '<') {
        semi++;
    }
    if (semi >= rem || src[semi] != ';') {
        return 0;
    }

    size_t elen = semi - 1;
    const char* ent = src + 1;
    uint32_t cp = 0;

    if (elen >= 2 && ent[0] == '#') {
        if (ent[1] == 'x' || ent[1] == 'X') {
            cp = (uint32_t)strtoul(ent + 2, NULL, 16);
        } else {
            cp = (uint32_t)strtoul(ent + 1, NULL, 10);
        }
    } else if (elen == 4 && strncasecmp(ent, "nbsp", 4) == 0) {
        cp = ' ';
    } else if (elen == 3 && strncasecmp(ent, "amp", 3) == 0) {
        cp = '&';
    } else if (elen == 2 && strncasecmp(ent, "lt", 2) == 0) {
        cp = '<';
    } else if (elen == 2 && strncasecmp(ent, "gt", 2) == 0) {
        cp = '>';
    } else if (elen == 4 && strncasecmp(ent, "quot", 4) == 0) {
        cp = '"';
    } else if (elen == 4 && strncasecmp(ent, "apos", 4) == 0) {
        cp = '\'';
    } else if (elen == 5 && strncasecmp(ent, "mdash", 5) == 0) {
        cp = 0x2014;
    } else if (elen == 5 && strncasecmp(ent, "ndash", 5) == 0) {
        cp = 0x2013;
    } else if (elen == 6 && strncasecmp(ent, "hellip", 6) == 0) {
        cp = 0x2026;
    } else if (elen == 5 && strncasecmp(ent, "ldquo", 5) == 0) {
        cp = 0x201C;
    } else if (elen == 5 && strncasecmp(ent, "rdquo", 5) == 0) {
        cp = 0x201D;
    } else if (elen == 5 && strncasecmp(ent, "lsquo", 5) == 0) {
        cp = 0x2018;
    } else if (elen == 5 && strncasecmp(ent, "rsquo", 5) == 0) {
        cp = 0x2019;
    } else {
        return semi + 1;  // Ignore unknown named entity cleanly
    }

    if (cp > 0) {
        *out_bytes = encode_utf8(cp, utf8_out);
    }
    return semi + 1;
}

static bool is_block_tag(const char* name, size_t nlen) {
    static const char* const BLOCKS[] = {
        "p",  "div", "br", "h1", "h2",         "h3",      "h4",      "h5",
        "h6", "li",  "tr", "hr", "blockquote", "section", "article", "header",
    };
    for (size_t i = 0; i < sizeof(BLOCKS) / sizeof(BLOCKS[0]); i++) {
        if (strlen(BLOCKS[i]) == nlen && strncasecmp(name, BLOCKS[i], nlen) == 0) {
            return true;
        }
    }
    return false;
}

static void write_xhtml_to_utxt(const uint8_t* html, size_t len, FILE* out_fp) {
    char obuf[4096];
    size_t opos = 0;
    int skip_depth = 0;
    int pending_nl = 0;
    bool pending_space = false;
    bool pending_explicit_space = false;
    bool wrote_any = false;

#define FLUSH_OBUF()                       \
    do {                                   \
        if (opos > 0) {                    \
            fwrite(obuf, 1, opos, out_fp); \
            opos = 0;                      \
        }                                  \
    } while (0)

#define EMIT_BYTES(ptr, cnt)            \
    do {                                \
        size_t _c = (cnt);              \
        if (opos + _c > sizeof(obuf)) { \
            FLUSH_OBUF();               \
        }                               \
        memcpy(obuf + opos, (ptr), _c); \
        opos += _c;                     \
    } while (0)

    size_t i = 0;
    while (i < len) {
        char c = (char)html[i];
        if (c == '<') {
            // Skip HTML comments <!-- ... -->
            if (i + 4 <= len && memcmp(html + i, "<!--", 4) == 0) {
                i += 4;
                while (i + 3 <= len && memcmp(html + i, "-->", 3) != 0) {
                    i++;
                }
                i = (i + 3 <= len) ? (i + 3) : len;
                continue;
            }
            size_t tstart = i + 1;
            size_t tend = tstart;
            while (tend < len && html[tend] != '>') {
                tend++;
            }
            if (tend >= len) {
                break;
            }

            // Parse tag name
            size_t p = tstart;
            bool closing = false;
            if (p < tend && html[p] == '/') {
                closing = true;
                p++;
            }
            while (p < tend && isspace((unsigned char)html[p])) {
                p++;
            }
            size_t nstart = p;
            while (p < tend && !isspace((unsigned char)html[p]) && html[p] != '/') {
                p++;
            }
            size_t nlen = p - nstart;
            const char* tname = (const char*)(html + nstart);

            bool is_skip_tag = (nlen == 4 && strncasecmp(tname, "head", 4) == 0)
                               || (nlen == 5 && strncasecmp(tname, "style", 5) == 0)
                               || (nlen == 6 && strncasecmp(tname, "script", 6) == 0)
                               || (nlen == 5 && strncasecmp(tname, "title", 5) == 0);
            if (is_skip_tag) {
                if (!closing) {
                    skip_depth++;
                } else if (skip_depth > 0) {
                    skip_depth--;
                }
            } else if (skip_depth == 0 && is_block_tag(tname, nlen)) {
                if (wrote_any && pending_nl < 1) {
                    pending_nl = 1;
                }
                pending_space = false;
                pending_explicit_space = false;
            }

            i = tend + 1;
            continue;
        }

        if (skip_depth > 0) {
            i++;
            continue;
        }

        if (c == '&') {
            char decoded[4];
            size_t dlen = 0;
            size_t used = decode_html_entity((const char*)(html + i), len - i, decoded, &dlen);
            if (used > 0) {
                if (dlen > 0) {
                    if (pending_nl > 0) {
                        const char nl = '\n';
                        EMIT_BYTES(&nl, 1);
                        pending_nl = 0;
                        pending_space = false;
                        pending_explicit_space = false;
                    } else if (pending_space) {
                        const char sp = ' ';
                        EMIT_BYTES(&sp, 1);
                        pending_space = false;
                        pending_explicit_space = false;
                    }
                    EMIT_BYTES(decoded, dlen);
                    wrote_any = true;
                }
                i += used;
                continue;
            }
        }

        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (wrote_any && pending_nl == 0) {
                pending_space = true;
                if (c == ' ') {
                    pending_explicit_space = true;
                }
            }
            i++;
            continue;
        }

        if (pending_nl > 0) {
            const char nl = '\n';
            EMIT_BYTES(&nl, 1);
            pending_nl = 0;
            pending_space = false;
            pending_explicit_space = false;
        } else if (pending_space) {
            // Preserve explicit spaces and ASCII word separators; drop HTML newline indentation
            // before multibyte CJK characters.
            if (pending_explicit_space || (uint8_t)c < 0x80) {
                const char sp = ' ';
                EMIT_BYTES(&sp, 1);
            }
            pending_space = false;
            pending_explicit_space = false;
        }

        EMIT_BYTES(&c, 1);
        wrote_any = true;
        i++;
    }

    if (wrote_any) {
        const char end_nl[2] = { '\n', '\n' };
        EMIT_BYTES(end_nl, 2);
    }
    FLUSH_OBUF();

#undef FLUSH_OBUF
#undef EMIT_BYTES
}

/* ============================================================================
 * Container / OPF Parsing & Cache Orchestration
 * ============================================================================ */

static bool find_opf_path(const char* container_xml, char* out_opf, size_t out_len) {
    const char* p = container_xml;
    while ((p = strstr(p, "<rootfile")) != NULL) {
        const char* end = strchr(p, '>');
        if (end == NULL) {
            break;
        }
        if (extract_xml_attr(p, end, "full-path", out_opf, out_len)) {
            return true;
        }
        p = end + 1;
    }
    return false;
}

static void extract_opf_title(const char* opf, char* out_title, size_t out_len) {
    out_title[0] = '\0';
    const char* p = strstr(opf, "<dc:title");
    if (p == NULL) {
        p = strstr(opf, "<title");
    }
    if (p == NULL) {
        return;
    }
    const char* gt = strchr(p, '>');
    if (gt == NULL) {
        return;
    }
    const char* end = strchr(gt + 1, '<');
    if (end == NULL) {
        return;
    }
    size_t w = 0;
    const char* s = gt + 1;
    while (s < end && w + 4 < out_len) {
        if (*s == '&') {
            char dec[4];
            size_t dlen = 0;
            size_t used = decode_html_entity(s, (size_t)(end - s), dec, &dlen);
            if (used > 0) {
                if (dlen > 0 && w + dlen < out_len) {
                    memcpy(out_title + w, dec, dlen);
                    w += dlen;
                }
                s += used;
                continue;
            }
        }
        if (*s != '\r' && *s != '\n') {
            out_title[w++] = *s;
        }
        s++;
    }
    out_title[w] = '\0';
}

static void join_zip_path(const char* base_dir, const char* rel, char* out, size_t out_len) {
    char decoded[EPUB_HREF_MAX];
    url_decode_into(rel, decoded, sizeof(decoded));
    // Strip fragment #anchor if present
    char* hash = strchr(decoded, '#');
    if (hash != NULL) {
        *hash = '\0';
    }
    if (base_dir[0] == '\0') {
        snprintf(out, out_len, "%s", decoded);
    } else {
        snprintf(out, out_len, "%s%s", base_dir, decoded);
    }
}

esp_err_t reader_epub_prepare_cache(
    const char* epub_path,
    char* out_utxt_path,
    size_t out_utxt_len,
    char* out_title,
    size_t out_title_len
) {
    if (epub_path == NULL || out_utxt_path == NULL || out_utxt_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    uint64_t hash = reader_fnv1a64(epub_path);
    snprintf(
        out_utxt_path, out_utxt_len, "%s/%016llx.utxt", READER_IDX_DIR, (unsigned long long)hash
    );
    char meta_path[READER_PATH_MAX];
    snprintf(
        meta_path, sizeof(meta_path), "%s/%016llx.emeta", READER_IDX_DIR, (unsigned long long)hash
    );

    // 1. Stat source EPUB & check valid cache hit
    if (reader_storage_acquire() != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    struct stat ep_st;
    if (stat(epub_path, &ep_st) != 0 || ep_st.st_size <= 0) {
        reader_storage_release();
        return ESP_ERR_NOT_FOUND;
    }
    uint32_t epub_size = (uint32_t)ep_st.st_size;

    FILE* mfp = fopen(meta_path, "rb");
    if (mfp != NULL) {
        epub_meta_t meta;
        struct stat ust;
        bool valid
            = (fread(&meta, 1, sizeof(meta), mfp) == sizeof(meta)
               && memcmp(meta.magic, "EPM1", 4) == 0 && meta.version == 1
               && meta.epub_size == epub_size && stat(out_utxt_path, &ust) == 0 && ust.st_size > 0);
        fclose(mfp);
        if (valid) {
            reader_storage_release();
            if (out_title != NULL && out_title_len > 0) {
                snprintf(out_title, out_title_len, "%s", meta.title);
            }
            ESP_LOGI(TAG, "EPUB cache hit: %s -> %s", epub_path, out_utxt_path);
            return ESP_OK;
        }
    }
    reader_storage_release();

    // 2. Open ZIP archive & locate OPF
    reader_zip_t zip;
    esp_err_t err = reader_zip_open(epub_path, &zip);
    if (err != ESP_OK) {
        return err;
    }

    char opf_path[READER_ZIP_NAME_MAX] = "";
    const reader_zip_entry_t* cont_ent = reader_zip_find(&zip, "META-INF/container.xml");
    if (cont_ent != NULL) {
        uint8_t* cbuf = NULL;
        size_t clen = 0;
        if (reader_zip_extract(&zip, cont_ent, &cbuf, &clen) == ESP_OK) {
            find_opf_path((const char*)cbuf, opf_path, sizeof(opf_path));
            heap_caps_free(cbuf);
        }
    }
    if (opf_path[0] == '\0') {
        // Fallback: search for first .opf file in ZIP
        for (uint32_t i = 0; i < zip.entry_count; i++) {
            const char* dot = strrchr(zip.entries[i].name, '.');
            if (dot != NULL && strcasecmp(dot, ".opf") == 0) {
                snprintf(opf_path, sizeof(opf_path), "%s", zip.entries[i].name);
                break;
            }
        }
    }

    const reader_zip_entry_t* opf_ent = reader_zip_find(&zip, opf_path);
    if (opf_ent == NULL) {
        reader_zip_close(&zip);
        ESP_LOGE(TAG, "OPF package not found in %s", epub_path);
        return ESP_ERR_NOT_FOUND;
    }

    char opf_dir[READER_ZIP_NAME_MAX] = "";
    const char* last_slash = strrchr(opf_path, '/');
    if (last_slash != NULL) {
        size_t dlen = (size_t)(last_slash - opf_path + 1);
        if (dlen < sizeof(opf_dir)) {
            memcpy(opf_dir, opf_path, dlen);
            opf_dir[dlen] = '\0';
        }
    }

    uint8_t* opf_buf = NULL;
    size_t opf_len = 0;
    err = reader_zip_extract(&zip, opf_ent, &opf_buf, &opf_len);
    if (err != ESP_OK) {
        reader_zip_close(&zip);
        return err;
    }

    char book_title[READER_NAME_MAX] = "";
    extract_opf_title((const char*)opf_buf, book_title, sizeof(book_title));
    if (book_title[0] == '\0') {
        const char* base = strrchr(epub_path, '/');
        snprintf(book_title, sizeof(book_title), "%s", base ? base + 1 : epub_path);
    }

    // 3. Parse OPF <manifest> items & <spine> reading order
    opf_item_t* items = (opf_item_t*)heap_caps_calloc(
        EPUB_MAX_ITEMS, sizeof(opf_item_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    int* spine
        = (int*)heap_caps_malloc(EPUB_MAX_ITEMS * sizeof(int), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (items == NULL || spine == NULL) {
        if (items != NULL) {
            heap_caps_free(items);
        }
        if (spine != NULL) {
            heap_caps_free(spine);
        }
        heap_caps_free(opf_buf);
        reader_zip_close(&zip);
        return ESP_ERR_NO_MEM;
    }

    int item_cnt = 0;
    const char* p = (const char*)opf_buf;
    while (item_cnt < EPUB_MAX_ITEMS && (p = strstr(p, "<item")) != NULL) {
        if (!isspace((unsigned char)p[5])) {
            p += 5;
            continue;
        }
        const char* end = strchr(p, '>');
        if (end == NULL) {
            break;
        }
        char id[EPUB_ID_MAX] = "";
        char href[EPUB_HREF_MAX] = "";
        if (extract_xml_attr(p, end, "id", id, sizeof(id))
            && extract_xml_attr(p, end, "href", href, sizeof(href))) {
            snprintf(items[item_cnt].id, EPUB_ID_MAX, "%s", id);
            snprintf(items[item_cnt].href, EPUB_HREF_MAX, "%s", href);
            item_cnt++;
        }
        p = end + 1;
    }

    int spine_cnt = 0;
    p = strstr((const char*)opf_buf, "<spine");
    if (p != NULL) {
        while (spine_cnt < EPUB_MAX_ITEMS && (p = strstr(p, "<itemref")) != NULL) {
            const char* end = strchr(p, '>');
            if (end == NULL) {
                break;
            }
            char idref[EPUB_ID_MAX] = "";
            if (extract_xml_attr(p, end, "idref", idref, sizeof(idref))) {
                for (int k = 0; k < item_cnt; k++) {
                    if (strcmp(items[k].id, idref) == 0) {
                        spine[spine_cnt++] = k;
                        break;
                    }
                }
            }
            p = end + 1;
        }
    }
    heap_caps_free(opf_buf);

    // 4. Stream each spine chapter XHTML -> cleaned UTF-8 .utxt cache
    if (reader_storage_acquire() != ESP_OK) {
        heap_caps_free(items);
        heap_caps_free(spine);
        reader_zip_close(&zip);
        return ESP_FAIL;
    }

    FILE* out_fp = fopen(out_utxt_path, "wb");
    if (out_fp == NULL) {
        reader_storage_release();
        heap_caps_free(items);
        heap_caps_free(spine);
        reader_zip_close(&zip);
        return ESP_FAIL;
    }

    fprintf(out_fp, "%s\n\n", book_title);

    int extracted_chapters = 0;
    for (int s = 0; s < spine_cnt; s++) {
        char chap_zip_path[READER_ZIP_NAME_MAX];
        join_zip_path(opf_dir, items[spine[s]].href, chap_zip_path, sizeof(chap_zip_path));
        const reader_zip_entry_t* cent = reader_zip_find(&zip, chap_zip_path);
        if (cent == NULL) {
            continue;
        }
        uint8_t* xhtml = NULL;
        size_t xlen = 0;
        if (reader_zip_extract(&zip, cent, &xhtml, &xlen) == ESP_OK) {
            write_xhtml_to_utxt(xhtml, xlen, out_fp);
            heap_caps_free(xhtml);
            extracted_chapters++;
        }
    }
    fclose(out_fp);

    if (extracted_chapters > 0) {
        FILE* wmeta = fopen(meta_path, "wb");
        if (wmeta != NULL) {
            epub_meta_t meta;
            memset(&meta, 0, sizeof(meta));
            memcpy(meta.magic, "EPM1", 4);
            meta.version = 1;
            meta.epub_size = epub_size;
            snprintf(meta.title, sizeof(meta.title), "%s", book_title);
            fwrite(&meta, 1, sizeof(meta), wmeta);
            fclose(wmeta);
        }
    }

    reader_storage_release();
    heap_caps_free(items);
    heap_caps_free(spine);
    reader_zip_close(&zip);

    if (extracted_chapters == 0) {
        ESP_LOGE(TAG, "No readable spine chapters extracted from %s", epub_path);
        return ESP_FAIL;
    }

    if (out_title != NULL && out_title_len > 0) {
        snprintf(out_title, out_title_len, "%s", book_title);
    }
    ESP_LOGI(
        TAG, "Cached EPUB '%s' (%d chapters) -> %s", book_title, extracted_chapters, out_utxt_path
    );
    return ESP_OK;
}

static bool has_img_ext(const char* name) {
    const char* dot = strrchr(name, '.');
    if (dot == NULL) {
        return false;
    }
    return strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0
           || strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".bmp") == 0;
}

esp_err_t reader_epub_extract_cover(const char* epub_path, uint8_t** out_img, size_t* out_img_len) {
    if (epub_path == NULL || out_img == NULL || out_img_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_img = NULL;
    *out_img_len = 0;

    reader_zip_t zip;
    esp_err_t err = reader_zip_open(epub_path, &zip);
    if (err != ESP_OK) {
        return err;
    }

    char opf_path[READER_ZIP_NAME_MAX] = "";
    const reader_zip_entry_t* cont_ent = reader_zip_find(&zip, "META-INF/container.xml");
    if (cont_ent != NULL) {
        uint8_t* cbuf = NULL;
        size_t clen = 0;
        if (reader_zip_extract(&zip, cont_ent, &cbuf, &clen) == ESP_OK) {
            find_opf_path((const char*)cbuf, opf_path, sizeof(opf_path));
            heap_caps_free(cbuf);
        }
    }

    char opf_dir[READER_ZIP_NAME_MAX] = "";
    const char* last_slash = strrchr(opf_path, '/');
    if (last_slash != NULL) {
        size_t dlen = (size_t)(last_slash - opf_path + 1);
        if (dlen < sizeof(opf_dir)) {
            memcpy(opf_dir, opf_path, dlen);
            opf_dir[dlen] = '\0';
        }
    }

    char cover_zip_path[READER_ZIP_NAME_MAX] = "";
    const reader_zip_entry_t* opf_ent = opf_path[0] ? reader_zip_find(&zip, opf_path) : NULL;
    if (opf_ent != NULL) {
        uint8_t* opf_buf = NULL;
        size_t opf_len = 0;
        if (reader_zip_extract(&zip, opf_ent, &opf_buf, &opf_len) == ESP_OK) {
            const char* opf = (const char*)opf_buf;
            char cover_id[EPUB_ID_MAX] = "";

            const char* p = opf;
            while ((p = strstr(p, "<meta")) != NULL) {
                const char* end = strchr(p, '>');
                if (end == NULL) {
                    break;
                }
                char mname[32] = "";
                if (extract_xml_attr(p, end, "name", mname, sizeof(mname))
                    && strcasecmp(mname, "cover") == 0) {
                    extract_xml_attr(p, end, "content", cover_id, sizeof(cover_id));
                    break;
                }
                p = end + 1;
            }

            p = opf;
            while ((p = strstr(p, "<item")) != NULL) {
                if (!isspace((unsigned char)p[5])) {
                    p += 5;
                    continue;
                }
                const char* end = strchr(p, '>');
                if (end == NULL) {
                    break;
                }
                char id[EPUB_ID_MAX] = "";
                char href[EPUB_HREF_MAX] = "";
                char props[64] = "";
                if (extract_xml_attr(p, end, "href", href, sizeof(href)) && has_img_ext(href)) {
                    bool is_epub3 = extract_xml_attr(p, end, "properties", props, sizeof(props))
                                    && strstr(props, "cover-image") != NULL;
                    bool is_epub2 = cover_id[0] != '\0'
                                    && extract_xml_attr(p, end, "id", id, sizeof(id))
                                    && strcmp(id, cover_id) == 0;
                    if (is_epub3 || is_epub2) {
                        join_zip_path(opf_dir, href, cover_zip_path, sizeof(cover_zip_path));
                        break;
                    }
                }
                p = end + 1;
            }
            heap_caps_free(opf_buf);
        }
    }

    const reader_zip_entry_t* target
        = cover_zip_path[0] ? reader_zip_find(&zip, cover_zip_path) : NULL;
    if (target == NULL) {
        for (uint32_t i = 0; i < zip.entry_count; i++) {
            if (!has_img_ext(zip.entries[i].name)) {
                continue;
            }
            const char* n = zip.entries[i].name;
            if (strstr(n, "cover") != NULL || strstr(n, "Cover") != NULL
                || strstr(n, "COVER") != NULL) {
                target = &zip.entries[i];
                break;
            }
        }
    }

    if (target == NULL) {
        reader_zip_close(&zip);
        return ESP_ERR_NOT_FOUND;
    }

    err = reader_zip_extract(&zip, target, out_img, out_img_len);
    reader_zip_close(&zip);
    return err;
}
