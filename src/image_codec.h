/* Pure-C11 image decoder, scaler and encoder (image_codec.c): PNG, JPEG
 * (baseline, extended, progressive, EXIF orientation), GIF, BMP, and WebP
 * lossless (VP8L); premultiplied-alpha Lanczos-3 / area scaler; PNG and
 * baseline JPEG encoders. Links only libc, libm and vendored zlib. */
#ifndef PIC_IMAGE_CODEC_H
#define PIC_IMAGE_CODEC_H

#include <stddef.h>

#include "image.h"

#define PIC_IMAGE_CODEC_MAX_DIM 16384
#define PIC_IMAGE_CODEC_MAX_PIXELS 67108864ULL /* 64M pixels */

/* Decoded RGBA8888 image (4 bytes per pixel, malloc'd). */
typedef struct {
    unsigned char *px;
    int w, h;
} pic_rgba;

void pic_rgba_free(pic_rgba *img);

/* Decodes PNG, JPEG, GIF (first frame), BMP or WebP lossless (VP8L) bytes
 * into RGBA8888, applying EXIF orientation (1..8) for JPEG and WebP.
 * Returns 0 on success, -1 on corrupt, oversized or unsupported input. */
int pic_image_decode(const unsigned char *data, size_t len, pic_rgba *out);

/* Returns EXIF orientation (1..8) from a JPEG APP1 or WebP EXIF chunk, or 1
 * when absent, malformed or another format. */
int pic_image_exif_orientation(const unsigned char *data, size_t len);

/* Scales SRC to DST_W x DST_H using a separable 2-pass premultiplied-alpha
 * filter (Lanczos-3, or box/area filter when downscaling by more than 2x).
 * Returns 0 on success, -1 on invalid dimensions or OOM. */
int pic_image_scale(const pic_rgba *src, int dst_w, int dst_h, pic_rgba *out);

/* Encodes IMG as an 8-bit PNG (RGB if all pixels are opaque, else RGBA) with
 * adaptive scanline filtering and vendored zlib deflate. Caller frees *OUT. */
int pic_image_encode_png(const pic_rgba *img, unsigned char **out, size_t *out_len);

/* Encodes IMG as a baseline YCbCr 4:2:0 JPEG at QUALITY (clamped to 1..100),
 * compositing semi-transparent pixels over white. Caller frees *OUT. */
int pic_image_encode_jpeg(const pic_rgba *img, int quality, unsigned char **out, size_t *out_len);

/* Codec callbacks registered with pic_image_codec_register() at startup. */
extern const pic_image_codec_ops pic_image_codec;

#endif
