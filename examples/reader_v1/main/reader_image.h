/**
 * @file reader_image.h
 * @brief Zero-dependency JPEG (ROM tjpgd) / PNG (ROM tinfl) / BMP image decoder,
 *        aspect-preserving resizer, and 16-gray Floyd-Steinberg 4bpp dithering engine.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Decode an in-memory JPEG, PNG, or BMP buffer into an 8-bit grayscale PSRAM buffer.
 * max_hint_dim guides ROM JPEG 1/1..1/8 prescaling to conserve PSRAM and decode time.
 * Caller must free *out_gray with heap_caps_free().
 */
esp_err_t reader_image_decode_gray8(
    const uint8_t* src, size_t src_len, int max_hint_dim, uint8_t** out_gray, int* out_w, int* out_h
);

/**
 * Resize an 8-bit grayscale image to (dst_w x dst_h) and dither to 4bpp (16 gray levels)
 * using Floyd-Steinberg error diffusion (2 pixels/byte, high nibble = left pixel).
 *
 * @param cover_crop true = center-crop to fill dst_w x dst_h completely (book covers);
 *                   false = aspect-fit letterboxed on white 0xFF (comic/document pages).
 * @param out_4bpp   Caller-supplied buffer of size ((dst_w + 1) / 2) * dst_h bytes.
 */
esp_err_t reader_image_resize_dither_4bpp(
    const uint8_t* src_gray,
    int src_w,
    int src_h,
    int dst_w,
    int dst_h,
    bool cover_crop,
    uint8_t* out_4bpp
);

/** Convenience wrapper: decode raw JPEG/PNG/BMP -> resize + 16-gray Floyd-Steinberg 4bpp. */
esp_err_t reader_image_decode_to_4bpp(
    const uint8_t* src, size_t src_len, int dst_w, int dst_h, bool cover_crop, uint8_t* out_4bpp
);

/** Blit a packed 4bpp image (high nibble left) onto the rotated EPDiy framebuffer. */
void reader_image_blit_4bpp(
    int dst_x, int dst_y, int w, int h, const uint8_t* src_4bpp, uint8_t* fb
);

#ifdef __cplusplus
}
#endif
