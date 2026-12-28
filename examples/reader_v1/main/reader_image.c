/**
 * @file reader_image.c
 * @brief ROM tjpgd JPEG + ROM tinfl PNG + BMP decoder and 16-gray Floyd-Steinberg ditherer.
 */

#include "reader_image.h"

#include <stdlib.h>
#include <string.h>

#include <epdiy.h>
#include <esp_heap_caps.h>
#include <esp_log.h>

#ifndef READER_IMG_USE_HOST_CODECS
#include <esp32s3/rom/tjpgd.h>
#include <miniz.h>
#else
extern size_t reader_img_host_zlib_inflate(
    void* out_buf, size_t out_len, const void* src_buf, size_t src_len
);
#endif

static const char* TAG = "reader_img";

#define IMG_MAX_DIM 4096
#define IMG_MAX_PIXELS (4u * 1024u * 1024u)
#define PNG_MAX_IDAT (2u * 1024u * 1024u)

static uint32_t rd_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint16_t rd_le16(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint8_t rgb_to_gray(uint8_t r, uint8_t g, uint8_t b) {
    return (uint8_t)((77u * r + 150u * g + 29u * b) >> 8);
}

static inline uint8_t blend_on_white(uint8_t gray, uint8_t alpha) {
    if (alpha == 255) {
        return gray;
    }
    if (alpha == 0) {
        return 255;
    }
    return (uint8_t)(((uint32_t)gray * alpha + 255u * (255u - alpha) + 127u) / 255u);
}

/* ============================================================================
 * 1. JPEG Decoder via ESP32-S3 ROM tjpgd (with 1/1..1/8 Prescaling)
 * ============================================================================ */

#ifndef READER_IMG_USE_HOST_CODECS
typedef struct {
    const uint8_t* src;
    size_t src_len;
    size_t pos;
    uint8_t* out_gray;
    int out_w;
    int out_h;
} jpeg_ctx_t;

static UINT jpeg_in_func(JDEC* jd, BYTE* buff, UINT nbyte) {
    jpeg_ctx_t* ctx = (jpeg_ctx_t*)jd->device;
    size_t rem = (ctx->pos < ctx->src_len) ? (ctx->src_len - ctx->pos) : 0;
    size_t take = (nbyte < rem) ? (size_t)nbyte : rem;
    if (buff != NULL && take > 0) {
        memcpy(buff, ctx->src + ctx->pos, take);
    }
    ctx->pos += take;
    return (UINT)take;
}

static UINT jpeg_out_func(JDEC* jd, void* bitmap, JRECT* rect) {
    jpeg_ctx_t* ctx = (jpeg_ctx_t*)jd->device;
    const uint8_t* rgb = (const uint8_t*)bitmap;
    int bw = (int)(rect->right - rect->left + 1);
    for (int y = rect->top; y <= rect->bottom; y++) {
        if (y >= ctx->out_h) {
            break;
        }
        uint8_t* dst = ctx->out_gray + (size_t)y * (size_t)ctx->out_w;
        const uint8_t* row_rgb = rgb + (size_t)(y - rect->top) * (size_t)bw * 3u;
        for (int x = rect->left; x <= rect->right; x++) {
            if (x >= ctx->out_w) {
                break;
            }
            const uint8_t* p = row_rgb + (size_t)(x - rect->left) * 3u;
            dst[x] = rgb_to_gray(p[0], p[1], p[2]);
        }
    }
    return 1;
}

static esp_err_t decode_jpeg_gray8(
    const uint8_t* src, size_t src_len, int max_hint_dim, uint8_t** out_gray, int* out_w, int* out_h
) {
    uint8_t* work = (uint8_t*)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (work == NULL) {
        return ESP_ERR_NO_MEM;
    }

    jpeg_ctx_t ctx = {
        .src = src,
        .src_len = src_len,
        .pos = 0,
        .out_gray = NULL,
        .out_w = 0,
        .out_h = 0,
    };

    JDEC jd;
    JRESULT jr = jd_prepare(&jd, jpeg_in_func, work, 4096, &ctx);
    if (jr != JDR_OK) {
        heap_caps_free(work);
        ESP_LOGW(TAG, "tjpgd prepare failed (%d)", (int)jr);
        return ESP_FAIL;
    }

    // Choose prescale factor (0=1:1, 1=1:2, 2=1:4, 3=1:8) to save PSRAM & decode time
    BYTE scale = 0;
    int target = max_hint_dim > 0 ? max_hint_dim : 1448;
    while (
        scale < 3
        && (((int)jd.width >> scale) > target * 2 || ((int)jd.height >> scale) > target * 2
            || ((uint64_t)(jd.width >> scale) * (uint64_t)(jd.height >> scale) > IMG_MAX_PIXELS))) {
        scale++;
    }

    int dw = (int)(jd.width >> scale);
    int dh = (int)(jd.height >> scale);
    if (dw <= 0 || dh <= 0 || (uint64_t)dw * (uint64_t)dh > IMG_MAX_PIXELS) {
        heap_caps_free(work);
        return ESP_ERR_INVALID_SIZE;
    }

    ctx.out_w = dw;
    ctx.out_h = dh;
    ctx.out_gray
        = (uint8_t*)heap_caps_malloc((size_t)dw * (size_t)dh, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ctx.out_gray == NULL) {
        heap_caps_free(work);
        return ESP_ERR_NO_MEM;
    }

    jr = jd_decomp(&jd, jpeg_out_func, scale);
    heap_caps_free(work);
    if (jr != JDR_OK) {
        heap_caps_free(ctx.out_gray);
        ESP_LOGW(TAG, "tjpgd decomp failed (%d)", (int)jr);
        return ESP_FAIL;
    }

    *out_gray = ctx.out_gray;
    *out_w = dw;
    *out_h = dh;
    return ESP_OK;
}
#endif

/* ============================================================================
 * 2. Minimal Non-Interlaced PNG Decoder (ROM tinfl zlib + All 5 PNG Filters)
 * ============================================================================ */

static uint8_t paeth_predictor(int a, int b, int c) {
    int p = a + b - c;
    int pa = abs(p - a);
    int pb = abs(p - b);
    int pc = abs(p - c);
    if (pa <= pb && pa <= pc) {
        return (uint8_t)a;
    }
    if (pb <= pc) {
        return (uint8_t)b;
    }
    return (uint8_t)c;
}

static esp_err_t decode_png_gray8(
    const uint8_t* src, size_t src_len, uint8_t** out_gray, int* out_w, int* out_h
) {
    static const uint8_t PNG_SIG[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    if (src_len < 33 || memcmp(src, PNG_SIG, 8) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t w = 0, h = 0;
    uint8_t bit_depth = 0, color_type = 0, interlace = 0;
    bool got_ihdr = false;

    uint8_t palette[256][3];
    uint8_t pal_alpha[256];
    memset(palette, 0, sizeof(palette));
    memset(pal_alpha, 255, sizeof(pal_alpha));
    size_t pal_count = 0;

    // Pass 1: parse IHDR/PLTE/tRNS and compute total IDAT compressed length
    size_t pos = 8;
    size_t total_idat = 0;
    while (pos + 12 <= src_len) {
        uint32_t clen = rd_be32(src + pos);
        const uint8_t* ctype = src + pos + 4;
        if (pos + 12 + (size_t)clen > src_len) {
            break;
        }
        const uint8_t* cdata = src + pos + 8;

        if (memcmp(ctype, "IHDR", 4) == 0 && clen >= 13) {
            w = rd_be32(cdata);
            h = rd_be32(cdata + 4);
            bit_depth = cdata[8];
            color_type = cdata[9];
            interlace = cdata[12];
            got_ihdr = true;
        } else if (memcmp(ctype, "PLTE", 4) == 0) {
            pal_count = clen / 3;
            if (pal_count > 256) {
                pal_count = 256;
            }
            for (size_t i = 0; i < pal_count; i++) {
                palette[i][0] = cdata[i * 3];
                palette[i][1] = cdata[i * 3 + 1];
                palette[i][2] = cdata[i * 3 + 2];
            }
        } else if (memcmp(ctype, "tRNS", 4) == 0 && color_type == 3) {
            size_t n = clen < 256 ? clen : 256;
            memcpy(pal_alpha, cdata, n);
        } else if (memcmp(ctype, "IDAT", 4) == 0) {
            total_idat += clen;
        } else if (memcmp(ctype, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + (size_t)clen;
    }

    if (!got_ihdr || interlace != 0 || w == 0 || h == 0 || w > IMG_MAX_DIM || h > IMG_MAX_DIM
        || (uint64_t)w * (uint64_t)h > IMG_MAX_PIXELS || total_idat == 0
        || total_idat > PNG_MAX_IDAT) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    int channels = 0;
    switch (color_type) {
        case 0:
            channels = 1;  // Grayscale
            break;
        case 2:
            channels = 3;  // RGB
            break;
        case 3:
            channels = 1;  // Indexed palette
            break;
        case 4:
            channels = 2;  // Gray + Alpha
            break;
        case 6:
            channels = 4;  // RGBA
            break;
        default:
            return ESP_ERR_NOT_SUPPORTED;
    }
    if (bit_depth != 1 && bit_depth != 2 && bit_depth != 4 && bit_depth != 8) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    // Pass 2: concatenate IDAT chunks
    uint8_t* idat = (uint8_t*)heap_caps_malloc(total_idat, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (idat == NULL) {
        return ESP_ERR_NO_MEM;
    }
    pos = 8;
    size_t ioff = 0;
    while (pos + 12 <= src_len) {
        uint32_t clen = rd_be32(src + pos);
        const uint8_t* ctype = src + pos + 4;
        if (pos + 12 + (size_t)clen > src_len) {
            break;
        }
        if (memcmp(ctype, "IDAT", 4) == 0) {
            memcpy(idat + ioff, src + pos + 8, clen);
            ioff += clen;
        } else if (memcmp(ctype, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + (size_t)clen;
    }

    size_t stride = ((size_t)w * (size_t)channels * (size_t)bit_depth + 7u) / 8u;
    size_t raw_len = (stride + 1u) * (size_t)h;
    uint8_t* raw = (uint8_t*)heap_caps_malloc(raw_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw == NULL) {
        heap_caps_free(idat);
        return ESP_ERR_NO_MEM;
    }

#ifndef READER_IMG_USE_HOST_CODECS
    size_t dec
        = tinfl_decompress_mem_to_mem(raw, raw_len, idat, total_idat, TINFL_FLAG_PARSE_ZLIB_HEADER);
    bool inflate_ok = (dec != TINFL_DECOMPRESS_MEM_TO_MEM_FAILED && dec >= raw_len);
#else
    size_t dec = reader_img_host_zlib_inflate(raw, raw_len, idat, total_idat);
    bool inflate_ok = (dec >= raw_len);
#endif
    heap_caps_free(idat);

    if (!inflate_ok) {
        heap_caps_free(raw);
        return ESP_FAIL;
    }

    // Unfilter scanlines in-place
    size_t bpp_step = ((size_t)channels * (size_t)bit_depth + 7u) / 8u;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t* row = raw + (size_t)y * (stride + 1u);
        uint8_t filter = row[0];
        uint8_t* cur = row + 1;
        const uint8_t* prev = (y > 0) ? (raw + (size_t)(y - 1u) * (stride + 1u) + 1u) : NULL;

        if (filter == 1) {
            for (size_t x = bpp_step; x < stride; x++) {
                cur[x] = (uint8_t)(cur[x] + cur[x - bpp_step]);
            }
        } else if (filter == 2 && prev != NULL) {
            for (size_t x = 0; x < stride; x++) {
                cur[x] = (uint8_t)(cur[x] + prev[x]);
            }
        } else if (filter == 3) {
            for (size_t x = 0; x < stride; x++) {
                int a = (x >= bpp_step) ? cur[x - bpp_step] : 0;
                int b = (prev != NULL) ? prev[x] : 0;
                cur[x] = (uint8_t)(cur[x] + ((a + b) >> 1));
            }
        } else if (filter == 4) {
            for (size_t x = 0; x < stride; x++) {
                int a = (x >= bpp_step) ? cur[x - bpp_step] : 0;
                int b = (prev != NULL) ? prev[x] : 0;
                int c = (prev != NULL && x >= bpp_step) ? prev[x - bpp_step] : 0;
                cur[x] = (uint8_t)(cur[x] + paeth_predictor(a, b, c));
            }
        }
    }

    // Convert scanlines -> 8-bit grayscale
    uint8_t* gray
        = (uint8_t*)heap_caps_malloc((size_t)w * (size_t)h, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (gray == NULL) {
        heap_caps_free(raw);
        return ESP_ERR_NO_MEM;
    }

    for (uint32_t y = 0; y < h; y++) {
        const uint8_t* cur = raw + (size_t)y * (stride + 1u) + 1u;
        uint8_t* dst = gray + (size_t)y * (size_t)w;
        for (uint32_t x = 0; x < w; x++) {
            if (color_type == 0) {
                if (bit_depth == 8) {
                    dst[x] = cur[x];
                } else {
                    int shift = 8 - bit_depth - (int)((x * bit_depth) & 7u);
                    uint8_t mask = (uint8_t)((1u << bit_depth) - 1u);
                    uint8_t v = (cur[(x * bit_depth) >> 3] >> shift) & mask;
                    dst[x] = (uint8_t)((v * 255u) / mask);
                }
            } else if (color_type == 2 && bit_depth == 8) {
                dst[x] = rgb_to_gray(cur[x * 3], cur[x * 3 + 1], cur[x * 3 + 2]);
            } else if (color_type == 3) {
                uint8_t idx = 0;
                if (bit_depth == 8) {
                    idx = cur[x];
                } else {
                    int shift = 8 - bit_depth - (int)((x * bit_depth) & 7u);
                    uint8_t mask = (uint8_t)((1u << bit_depth) - 1u);
                    idx = (cur[(x * bit_depth) >> 3] >> shift) & mask;
                }
                uint8_t g = rgb_to_gray(palette[idx][0], palette[idx][1], palette[idx][2]);
                dst[x] = blend_on_white(g, pal_alpha[idx]);
            } else if (color_type == 4 && bit_depth == 8) {
                dst[x] = blend_on_white(cur[x * 2], cur[x * 2 + 1]);
            } else if (color_type == 6 && bit_depth == 8) {
                uint8_t g = rgb_to_gray(cur[x * 4], cur[x * 4 + 1], cur[x * 4 + 2]);
                dst[x] = blend_on_white(g, cur[x * 4 + 3]);
            } else {
                dst[x] = 255;
            }
        }
    }

    heap_caps_free(raw);
    *out_gray = gray;
    *out_w = (int)w;
    *out_h = (int)h;
    return ESP_OK;
}

/* ============================================================================
 * 3. Uncompressed BMP Decoder (8/24/32-bit fallback)
 * ============================================================================ */

static esp_err_t decode_bmp_gray8(
    const uint8_t* src, size_t src_len, uint8_t** out_gray, int* out_w, int* out_h
) {
    if (src_len < 54 || src[0] != 'B' || src[1] != 'M') {
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t data_off = rd_le32(src + 10);
    int32_t w = (int32_t)rd_le32(src + 18);
    int32_t raw_h = (int32_t)rd_le32(src + 22);
    uint16_t bpp = rd_le16(src + 28);
    uint32_t comp = rd_le32(src + 30);

    bool top_down = raw_h < 0;
    int32_t h = top_down ? -raw_h : raw_h;
    if (comp != 0 || (bpp != 8 && bpp != 24 && bpp != 32) || w <= 0 || h <= 0 || w > IMG_MAX_DIM
        || h > IMG_MAX_DIM || (uint64_t)w * (uint64_t)h > IMG_MAX_PIXELS) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    size_t row_bytes = (((size_t)w * bpp + 31u) / 32u) * 4u;
    if ((size_t)data_off + row_bytes * (size_t)h > src_len) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t* gray
        = (uint8_t*)heap_caps_malloc((size_t)w * (size_t)h, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (gray == NULL) {
        return ESP_ERR_NO_MEM;
    }

    for (int y = 0; y < h; y++) {
        int sy = top_down ? y : (h - 1 - y);
        const uint8_t* row = src + data_off + (size_t)sy * row_bytes;
        uint8_t* dst = gray + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            if (bpp == 8) {
                dst[x] = row[x];
            } else {
                int step = bpp / 8;
                dst[x] = rgb_to_gray(row[x * step + 2], row[x * step + 1], row[x * step]);
            }
        }
    }

    *out_gray = gray;
    *out_w = (int)w;
    *out_h = (int)h;
    return ESP_OK;
}

/* ============================================================================
 * Public Decode + Area/Bilinear Resize + Floyd-Steinberg 4bpp Dithering
 * ============================================================================ */

esp_err_t reader_image_decode_gray8(
    const uint8_t* src, size_t src_len, int max_hint_dim, uint8_t** out_gray, int* out_w, int* out_h
) {
    if (src == NULL || src_len < 8 || out_gray == NULL || out_w == NULL || out_h == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_gray = NULL;
    *out_w = 0;
    *out_h = 0;

    if (src[0] == 0x89 && src[1] == 'P' && src[2] == 'N' && src[3] == 'G') {
        return decode_png_gray8(src, src_len, out_gray, out_w, out_h);
    }
    if (src[0] == 'B' && src[1] == 'M') {
        return decode_bmp_gray8(src, src_len, out_gray, out_w, out_h);
    }
    if (src[0] == 0xFF && src[1] == 0xD8) {
#ifndef READER_IMG_USE_HOST_CODECS
        return decode_jpeg_gray8(src, src_len, max_hint_dim, out_gray, out_w, out_h);
#else
        (void)max_hint_dim;
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static uint8_t sample_area_gray(
    const uint8_t* src, int sw, int sh, float sx0, float sy0, float sx1, float sy1
) {
    int ix0 = (int)sx0;
    int iy0 = (int)sy0;
    int ix1 = (int)sx1;
    int iy1 = (int)sy1;
    if (ix0 < 0) {
        ix0 = 0;
    }
    if (iy0 < 0) {
        iy0 = 0;
    }
    if (ix1 >= sw) {
        ix1 = sw - 1;
    }
    if (iy1 >= sh) {
        iy1 = sh - 1;
    }
    if (ix1 <= ix0 && iy1 <= iy0) {
        return src[(size_t)iy0 * (size_t)sw + (size_t)ix0];
    }

    // Box-average downscaling prevents moire artifacts on manga screentones
    uint32_t sum = 0;
    uint32_t cnt = 0;
    int step_x = (ix1 - ix0 > 4) ? ((ix1 - ix0) / 4) : 1;
    int step_y = (iy1 - iy0 > 4) ? ((iy1 - iy0) / 4) : 1;
    for (int y = iy0; y <= iy1; y += step_y) {
        const uint8_t* row = src + (size_t)y * (size_t)sw;
        for (int x = ix0; x <= ix1; x += step_x) {
            sum += row[x];
            cnt++;
        }
    }
    return (cnt > 0) ? (uint8_t)(sum / cnt) : 255;
}

esp_err_t reader_image_resize_dither_4bpp(
    const uint8_t* src_gray,
    int src_w,
    int src_h,
    int dst_w,
    int dst_h,
    bool cover_crop,
    uint8_t* out_4bpp
) {
    if (src_gray == NULL || out_4bpp == NULL || src_w <= 0 || src_h <= 0 || dst_w <= 0
        || dst_h <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t row_bytes = (size_t)((dst_w + 1) / 2);
    memset(out_4bpp, 0xFF, row_bytes * (size_t)dst_h);

    // Compute source crop & destination viewport preserving aspect ratio
    float src_crop_x = 0.0f;
    float src_crop_y = 0.0f;
    float src_crop_w = (float)src_w;
    float src_crop_h = (float)src_h;
    int view_x = 0;
    int view_y = 0;
    int view_w = dst_w;
    int view_h = dst_h;

    float src_ar = (float)src_w / (float)src_h;
    float dst_ar = (float)dst_w / (float)dst_h;
    if (cover_crop) {
        if (src_ar > dst_ar) {
            src_crop_w = (float)src_h * dst_ar;
            src_crop_x = ((float)src_w - src_crop_w) * 0.5f;
        } else {
            src_crop_h = (float)src_w / dst_ar;
            src_crop_y = ((float)src_h - src_crop_h) * 0.5f;
        }
    } else {
        if (src_ar > dst_ar) {
            view_h = (int)((float)dst_w / src_ar);
            if (view_h < 1) {
                view_h = 1;
            }
            view_y = (dst_h - view_h) / 2;
        } else {
            view_w = (int)((float)dst_h * src_ar);
            if (view_w < 1) {
                view_w = 1;
            }
            view_x = (dst_w - view_w) / 2;
        }
    }

    int16_t* err_cur = (int16_t*)calloc((size_t)(view_w + 2), sizeof(int16_t));
    int16_t* err_nxt = (int16_t*)calloc((size_t)(view_w + 2), sizeof(int16_t));
    if (err_cur == NULL || err_nxt == NULL) {
        free(err_cur);
        free(err_nxt);
        return ESP_ERR_NO_MEM;
    }

    float step_x = src_crop_w / (float)view_w;
    float step_y = src_crop_h / (float)view_h;

    for (int y = 0; y < view_h; y++) {
        memset(err_nxt, 0, (size_t)(view_w + 2) * sizeof(int16_t));
        float sy0 = src_crop_y + (float)y * step_y;
        float sy1 = sy0 + step_y;
        uint8_t* dst_row = out_4bpp + (size_t)(view_y + y) * row_bytes;

        for (int x = 0; x < view_w; x++) {
            float sx0 = src_crop_x + (float)x * step_x;
            float sx1 = sx0 + step_x;
            int val = (int)sample_area_gray(src_gray, src_w, src_h, sx0, sy0, sx1, sy1)
                      + (int)err_cur[x + 1];
            if (val < 0) {
                val = 0;
            } else if (val > 255) {
                val = 255;
            }

            // Quantize to 16 grayscale levels (0..15)
            int q4 = (val + 8) >> 4;
            if (q4 > 15) {
                q4 = 15;
            }
            int quant = q4 * 17;
            int err = val - quant;

            // Floyd-Steinberg error diffusion (7/16, 3/16, 5/16, 1/16)
            err_cur[x + 2] = (int16_t)(err_cur[x + 2] + ((err * 7) >> 4));
            err_nxt[x] = (int16_t)(err_nxt[x] + ((err * 3) >> 4));
            err_nxt[x + 1] = (int16_t)(err_nxt[x + 1] + ((err * 5) >> 4));
            err_nxt[x + 2] = (int16_t)(err_nxt[x + 2] + (err >> 4));

            int dx = view_x + x;
            uint8_t* byte_p = &dst_row[dx >> 1];
            if ((dx & 1) == 0) {
                *byte_p = (uint8_t)((*byte_p & 0x0Fu) | ((uint8_t)q4 << 4));
            } else {
                *byte_p = (uint8_t)((*byte_p & 0xF0u) | (uint8_t)q4);
            }
        }

        int16_t* tmp = err_cur;
        err_cur = err_nxt;
        err_nxt = tmp;
    }

    free(err_cur);
    free(err_nxt);
    return ESP_OK;
}

esp_err_t reader_image_decode_to_4bpp(
    const uint8_t* src, size_t src_len, int dst_w, int dst_h, bool cover_crop, uint8_t* out_4bpp
) {
    uint8_t* gray = NULL;
    int sw = 0, sh = 0;
    int hint = dst_w > dst_h ? dst_w : dst_h;
    esp_err_t err = reader_image_decode_gray8(src, src_len, hint, &gray, &sw, &sh);
    if (err != ESP_OK) {
        return err;
    }
    err = reader_image_resize_dither_4bpp(gray, sw, sh, dst_w, dst_h, cover_crop, out_4bpp);
    heap_caps_free(gray);
    return err;
}

void reader_image_blit_4bpp(
    int dst_x, int dst_y, int w, int h, const uint8_t* src_4bpp, uint8_t* fb
) {
    if (src_4bpp == NULL || fb == NULL || w <= 0 || h <= 0) {
        return;
    }
    size_t row_bytes = (size_t)((w + 1) / 2);
    for (int y = 0; y < h; y++) {
        const uint8_t* row = src_4bpp + (size_t)y * row_bytes;
        int py = dst_y + y;
        for (int x = 0; x < w; x++) {
            uint8_t b = row[x >> 1];
            uint8_t nib = (x & 1) ? (b & 0x0Fu) : (uint8_t)(b >> 4);
            epd_draw_pixel(dst_x + x, py, (uint8_t)((nib << 4) | nib), fb);
        }
    }
}
