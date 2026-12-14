/* Images as Pi takes them: mime.ts's detection, image-process.ts's inline
 * types, auto-resize/conversion orchestration over the codec seam, and base64. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "image.h"

static const pic_image_codec_ops *img_codec;

void pic_image_codec_register(const pic_image_codec_ops *ops) { img_codec = ops; }

void pic_image_result_free(pic_image_result *r) {
    if (r) {
        free(r->owned);
        memset(r, 0, sizeof *r);
    }
}

void pic_image_prep_free(pic_image_prep *p) {
    if (p) {
        for (size_t i = 0; i < p->nowned; i++) {
            free(p->owned[i]);
        }
        free(p->owned);
        p->owned = NULL;
        p->nowned = 0;
    }
}

static int img_starts(const unsigned char *b, size_t n, size_t at, const char *text) {
    size_t k = strlen(text);
    return n >= at + k && memcmp(b + at, text, k) == 0;
}

static unsigned long be32(const unsigned char *b, size_t at) {
    return (unsigned long)b[at] << 24 | (unsigned long)b[at + 1] << 16 | (unsigned long)b[at + 2] << 8 | b[at + 3];
}

static unsigned long le32(const unsigned char *b, size_t at) {
    return (unsigned long)b[at] | (unsigned long)b[at + 1] << 8 | (unsigned long)b[at + 2] << 16 |
           (unsigned long)b[at + 3] << 24;
}

static unsigned le16(const unsigned char *b, size_t at) { return (unsigned)b[at] | (unsigned)b[at + 1] << 8; }

static size_t img_b64_len(size_t n) { return ((n + 2) / 3) * 4; }

/* An acTL chunk before the first IDAT: an animated PNG. */
static int animated_png(const unsigned char *b, size_t n) {
    size_t at = 8;
    while (at + 8 <= n) {
        unsigned long len = be32(b, at);
        if (img_starts(b, n, at + 4, "acTL")) {
            return 1;
        }
        if (img_starts(b, n, at + 4, "IDAT")) {
            return 0;
        }
        if (len > n || at + 12 + len > n) {
            return 0;
        }
        at += 12 + len;
    }
    return 0;
}

static int bmp(const unsigned char *b, size_t n) {
    unsigned long size, offset, dib;
    unsigned planes, bits;
    if (n < 26) {
        return 0;
    }
    size = le32(b, 2);
    offset = le32(b, 10);
    dib = le32(b, 14);
    if ((size != 0 && size < 26) || offset < 14 + dib || (size != 0 && offset >= size)) {
        return 0;
    }
    if (dib == 12) {
        planes = le16(b, 22);
        bits = le16(b, 24);
    } else if (dib >= 40 && dib <= 124) {
        if (n < 30) {
            return 0;
        }
        planes = le16(b, 26);
        bits = le16(b, 28);
    } else {
        return 0;
    }
    return planes == 1 && (bits == 1 || bits == 4 || bits == 8 || bits == 16 || bits == 24 || bits == 32);
}

const char *pic_image_sniff(const unsigned char *b, size_t n) {
    static const unsigned char png[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    if (!b || n < 3) {
        return NULL;
    }
    if (b[0] == 0xff && b[1] == 0xd8 && b[2] == 0xff) {
        return n > 3 && b[3] == 0xf7 ? NULL : "image/jpeg";
    }
    if (n >= 8 && memcmp(b, png, 8) == 0) {
        return n >= 16 && be32(b, 8) == 13 && img_starts(b, n, 12, "IHDR") && !animated_png(b, n) ? "image/png" : NULL;
    }
    if (img_starts(b, n, 0, "GIF87a") || img_starts(b, n, 0, "GIF89a")) {
        return "image/gif";
    }
    if (img_starts(b, n, 0, "RIFF") && img_starts(b, n, 8, "WEBP")) {
        return "image/webp";
    }
    if (img_starts(b, n, 0, "BM") && bmp(b, n)) {
        return "image/bmp";
    }
    return NULL;
}

const char *pic_image_inline_mime(const char *declared) {
    size_t n = 0;
    if (!declared) {
        return NULL;
    }
    while (declared[n] && declared[n] != ';') {
        n++;
    }
    while (n > 0 && (declared[n - 1] == ' ' || declared[n - 1] == '\t')) {
        n--;
    }
    while (n > 0 && (*declared == ' ' || *declared == '\t')) {
        declared++;
        n--;
    }
    if (n == 9 && strncasecmp(declared, "image/png", 9) == 0) {
        return "image/png";
    }
    if ((n == 10 && strncasecmp(declared, "image/jpeg", 10) == 0) || (n == 9 && strncasecmp(declared, "image/jpg", 9) == 0)) {
        return "image/jpeg";
    }
    if (n == 9 && strncasecmp(declared, "image/gif", 9) == 0) {
        return "image/gif";
    }
    if (n == 10 && strncasecmp(declared, "image/webp", 10) == 0) {
        return "image/webp";
    }
    return NULL;
}

/* CRC-32 (ISO 3309, as PNG's chunks carry it). */
static unsigned long crc32_of(const unsigned char *b, size_t n) {
    unsigned long c = 0xffffffffUL;
    for (size_t i = 0; i < n; i++) {
        c ^= b[i];
        for (int k = 0; k < 8; k++) {
            c = c & 1 ? 0xedb88320UL ^ (c >> 1) : c >> 1;
        }
    }
    return c ^ 0xffffffffUL;
}

/* PNG: the IHDR chunk first, its CRC right, a known bit depth and colour
 * type, no animation. */
static int png_size(const unsigned char *b, size_t n, long *w, long *h) {
    unsigned depth, color;
    if (n < 33 || be32(b, 8) != 13 || !img_starts(b, n, 12, "IHDR") || crc32_of(b + 12, 17) != be32(b, 29) ||
        animated_png(b, n)) {
        return 0;
    }
    *w = (long)be32(b, 16);
    *h = (long)be32(b, 20);
    depth = b[24];
    color = b[25];
    return (color == 0 && (depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16)) ||
           ((color == 2 || color == 4 || color == 6) && (depth == 8 || depth == 16)) ||
           (color == 3 && (depth == 1 || depth == 2 || depth == 4 || depth == 8));
}

/* JPEG: segments from SOI to the first start-of-frame marker, which holds
 * the size; a scan (SOS) or the end before any frame is not an image. */
static int jpeg_size(const unsigned char *b, size_t n, long *w, long *h) {
    size_t at = 2;
    while (at + 4 <= n) {
        unsigned m;
        size_t len;
        if (b[at] != 0xff) {
            return 0;
        }
        m = b[at + 1];
        if (m == 0xff) { /* fill byte */
            at++;
            continue;
        }
        if (m == 0x01 || (m >= 0xd0 && m <= 0xd7)) { /* no length */
            at += 2;
            continue;
        }
        if (m == 0xd8 || m == 0xd9 || m == 0xda) {
            return 0;
        }
        len = (size_t)b[at + 2] << 8 | b[at + 3];
        if (len < 2 || at + 2 + len > n) {
            return 0;
        }
        if (m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) {
            if (len < 8) {
                return 0;
            }
            *h = (long)((unsigned)b[at + 5] << 8 | b[at + 6]);
            *w = (long)((unsigned)b[at + 7] << 8 | b[at + 8]);
            return 1;
        }
        at += 2 + len;
    }
    return 0;
}

/* GIF: the logical screen descriptor. */
static int gif_size(const unsigned char *b, size_t n, long *w, long *h) {
    if (n < 13) {
        return 0;
    }
    *w = (long)le16(b, 6);
    *h = (long)le16(b, 8);
    return 1;
}

/* WebP: a RIFF whose size fits, then a VP8 (lossy key frame), VP8L
 * (lossless) or VP8X (extended) chunk. */
static int webp_size(const unsigned char *b, size_t n, long *w, long *h) {
    if (n < 30 || le32(b, 4) < 4 || le32(b, 4) > n - 8 || le32(b, 16) > n - 20) {
        return 0;
    }
    if (img_starts(b, n, 12, "VP8 ")) {
        if ((b[20] & 1) != 0 || b[23] != 0x9d || b[24] != 0x01 || b[25] != 0x2a) {
            return 0; /* not a key frame */
        }
        *w = (long)(le16(b, 26) & 0x3fff);
        *h = (long)(le16(b, 28) & 0x3fff);
        return 1;
    }
    if (img_starts(b, n, 12, "VP8L")) {
        unsigned long bits = le32(b, 21);
        if (b[20] != 0x2f || (bits >> 29) != 0) {
            return 0; /* signature, version 0 */
        }
        *w = (long)(bits & 0x3fff) + 1;
        *h = (long)(bits >> 14 & 0x3fff) + 1;
        return 1;
    }
    if (img_starts(b, n, 12, "VP8X")) {
        *w = (long)(b[24] | (unsigned long)b[25] << 8 | (unsigned long)b[26] << 16) + 1;
        *h = (long)(b[27] | (unsigned long)b[28] << 8 | (unsigned long)b[29] << 16) + 1;
        return 1;
    }
    return 0;
}

static int set_why(char *why, size_t cap, int rc, const char *fmt, long a, long b) {
    if (why && cap) {
        (void)snprintf(why, cap, fmt, a, b);
    }
    return rc;
}

static const char *img_declared_mime(const char *declared) {
    size_t n = 0;
    const char *want = pic_image_inline_mime(declared);
    if (want || !declared) {
        return want;
    }
    while (declared[n] && declared[n] != ';') {
        n++;
    }
    while (n > 0 && (declared[n - 1] == ' ' || declared[n - 1] == '\t')) {
        n--;
    }
    while (n > 0 && (*declared == ' ' || *declared == '\t')) {
        declared++;
        n--;
    }
    return n == 9 && strncasecmp(declared, "image/bmp", 9) == 0 ? "image/bmp" : NULL;
}

int pic_image_inspect(pic_image *img, const char *declared, char *why, size_t cap) {
    const char *mime = pic_image_sniff(img->data, img->len < 4100 ? img->len : 4100), *want = NULL;
    long w = 0, h = 0;
    int ok;
    img->width = img->height = 0;
    if (!mime) {
        return set_why(why, cap, PIC_IMAGE_INVALID, "not a PNG, JPEG, GIF, WebP or BMP image", 0, 0);
    }
    if (declared) {
        want = img_declared_mime(declared);
    }
    if (declared && (!want || strcmp(want, mime) != 0)) {
        if (why && cap) {
            (void)snprintf(why, cap, "declared %.40s but the data is %s", declared, mime);
        }
        return PIC_IMAGE_MISMATCH;
    }
    img->mime = mime;
    if (strcmp(mime, "image/bmp") == 0) {
        return set_why(why, cap, PIC_IMAGE_UNSUPPORTED, "BMP is not an inline type", 0, 0);
    }
    ok = strcmp(mime, "image/png") == 0    ? png_size(img->data, img->len, &w, &h)
         : strcmp(mime, "image/jpeg") == 0 ? jpeg_size(img->data, img->len, &w, &h)
         : strcmp(mime, "image/gif") == 0  ? gif_size(img->data, img->len, &w, &h)
                                           : webp_size(img->data, img->len, &w, &h);
    if (!ok || w <= 0 || h <= 0) {
        if (why && cap) {
            (void)snprintf(why, cap, "the %s header is invalid", mime);
        }
        return PIC_IMAGE_INVALID;
    }
    img->width = w;
    img->height = h;
    return PIC_IMAGE_OK;
}

int pic_image_fit(pic_image *img, char *why, size_t cap) {
    if (img->width > PIC_IMAGE_MAX_SIDE || img->height > PIC_IMAGE_MAX_SIDE) {
        return set_why(why, cap, PIC_IMAGE_TOO_LARGE, "%ldx%ld pixels; at most 8000 a side", img->width, img->height);
    }
    if (img_b64_len(img->len) >= PIC_IMAGE_MAX_BASE64) {
        return set_why(why, cap, PIC_IMAGE_TOO_LARGE, "over the 4.5MB inline limit", 0, 0);
    }
    return PIC_IMAGE_OK;
}

int pic_image_check(pic_image *img, const char *declared, char *why, size_t cap) {
    int rc = pic_image_inspect(img, declared, why, cap);
    return rc == PIC_IMAGE_OK ? pic_image_fit(img, why, cap) : rc;
}

static void img_format_hint(char *hint, size_t cap, const char *converted_from, const char *out_mime, long orig_w,
                            long orig_h, long new_w, long new_h, int was_resized) {
    size_t used = 0;
    hint[0] = '\0';
    if (converted_from && out_mime && strcmp(converted_from, out_mime) != 0) {
        int n = snprintf(hint, cap, "[Image converted from %s to %s.]", converted_from, out_mime);
        if (n > 0) {
            used = (size_t)n < cap ? (size_t)n : cap - 1;
        }
    }
    if (was_resized && new_w > 0 && new_h > 0 && (orig_w != new_w || orig_h != new_h)) {
        double scale = (double)orig_w / (double)new_w;
        (void)snprintf(hint + used, cap - used,
                       "%s[Image: original %ldx%ld, displayed at %ldx%ld. Multiply coordinates by %.2f to map to original image.]",
                       used ? "\n" : "", orig_w, orig_h, new_w, new_h, scale);
    }
}

/* Encodes RGBA pixels (orig_w x orig_h) to fit <= PIC_IMAGE_RESIZE_MAX_DIM and < PIC_IMAGE_MAX_BASE64,
 * matching Pi's image-resize-core.ts strategy. Takes ownership of PX (always frees it). */
static int img_resize_rgba(unsigned char *px, int orig_w, int orig_h, const char *converted_from, pic_image_result *out,
                           char *why, size_t cap) {
    int cur_w = orig_w, cur_h = orig_h;
    if (cur_w > PIC_IMAGE_RESIZE_MAX_DIM) {
        cur_h = (int)(((double)cur_h * (double)PIC_IMAGE_RESIZE_MAX_DIM) / (double)cur_w + 0.5);
        if (cur_h < 1) {
            cur_h = 1;
        }
        cur_w = PIC_IMAGE_RESIZE_MAX_DIM;
    }
    if (cur_h > PIC_IMAGE_RESIZE_MAX_DIM) {
        cur_w = (int)(((double)cur_w * (double)PIC_IMAGE_RESIZE_MAX_DIM) / (double)cur_h + 0.5);
        if (cur_w < 1) {
            cur_w = 1;
        }
        cur_h = PIC_IMAGE_RESIZE_MAX_DIM;
    }

    for (;;) {
        unsigned char *scaled = NULL;
        const unsigned char *work = px;
        unsigned char *png_buf = NULL, *jpg_buf = NULL;
        size_t png_len = 0, jpg_len = 0;
        int ok_png, ok_jpg;
        if (cur_w != orig_w || cur_h != orig_h) {
            if (img_codec->scale(px, orig_w, orig_h, cur_w, cur_h, &scaled) != 0) {
                free(px);
                return set_why(why, cap, PIC_IMAGE_TOO_LARGE, "could not resize image", 0, 0);
            }
            work = scaled;
        }
        ok_png = img_codec->encode_png(work, cur_w, cur_h, &png_buf, &png_len) == 0;
        ok_jpg = img_codec->encode_jpeg(work, cur_w, cur_h, PIC_IMAGE_DEFAULT_JPEG_QUALITY, &jpg_buf, &jpg_len) == 0;

        /* Prefer the smaller of PNG and default-quality JPEG when it fits. */
        {
            unsigned char *best = NULL;
            size_t best_len = 0;
            const char *best_mime = NULL;
            int png_fits = ok_png && img_b64_len(png_len) < PIC_IMAGE_MAX_BASE64;
            int jpg_fits = ok_jpg && img_b64_len(jpg_len) < PIC_IMAGE_MAX_BASE64;
            if (png_fits && jpg_fits) {
                if (jpg_len < png_len) {
                    best = jpg_buf;
                    best_len = jpg_len;
                    best_mime = "image/jpeg";
                    jpg_buf = NULL;
                } else {
                    best = png_buf;
                    best_len = png_len;
                    best_mime = "image/png";
                    png_buf = NULL;
                }
            } else if (jpg_fits) {
                best = jpg_buf;
                best_len = jpg_len;
                best_mime = "image/jpeg";
                jpg_buf = NULL;
            } else if (png_fits) {
                best = png_buf;
                best_len = png_len;
                best_mime = "image/png";
                png_buf = NULL;
            }
            free(png_buf);
            free(jpg_buf);
            if (!best) {
                static const int qualities[3] = {70, 55, 40};
                for (size_t qi = 0; qi < 3; qi++) {
                    unsigned char *qb = NULL;
                    size_t ql = 0;
                    if (img_codec->encode_jpeg(work, cur_w, cur_h, qualities[qi], &qb, &ql) == 0) {
                        if (img_b64_len(ql) < PIC_IMAGE_MAX_BASE64) {
                            best = qb;
                            best_len = ql;
                            best_mime = "image/jpeg";
                            break;
                        }
                        free(qb);
                    }
                }
            }
            free(scaled);
            if (best) {
                free(px);
                out->mime = best_mime;
                out->owned = best;
                out->data = best;
                out->len = best_len;
                out->width = cur_w;
                out->height = cur_h;
                out->orig_width = orig_w;
                out->orig_height = orig_h;
                out->was_resized = (cur_w != orig_w || cur_h != orig_h);
                img_format_hint(out->hint, sizeof out->hint, converted_from, best_mime, orig_w, orig_h, cur_w, cur_h,
                                out->was_resized);
                return PIC_IMAGE_OK;
            }
        }

        if (cur_w == 1 && cur_h == 1) {
            break;
        }
        {
            int next_w = cur_w == 1 ? 1 : (int)((double)cur_w * 0.75);
            int next_h = cur_h == 1 ? 1 : (int)((double)cur_h * 0.75);
            if (next_w < 1) {
                next_w = 1;
            }
            if (next_h < 1) {
                next_h = 1;
            }
            if (next_w == cur_w && next_h == cur_h) {
                break;
            }
            cur_w = next_w;
            cur_h = next_h;
        }
    }

    free(px);
    return set_why(why, cap, PIC_IMAGE_TOO_LARGE, "could not be resized below the 4.5MB inline limit", 0, 0);
}

static int img_codec_full(void) {
    return img_codec && img_codec->decode && img_codec->scale && img_codec->encode_png && img_codec->encode_jpeg;
}

int pic_image_process(const unsigned char *data, size_t len, const char *declared, int auto_resize,
                      pic_image_result *out, char *why, size_t cap) {
    pic_image img;
    int rc;
    memset(out, 0, sizeof *out);
    if (!data || len == 0) {
        return set_why(why, cap, PIC_IMAGE_INVALID, "not a PNG, JPEG, GIF, WebP or BMP image", 0, 0);
    }
    img.mime = NULL;
    img.data = data;
    img.len = len;
    img.width = img.height = 0;

    rc = pic_image_inspect(&img, declared, why, cap);
    if (rc == PIC_IMAGE_UNSUPPORTED && img.mime && strcmp(img.mime, "image/bmp") == 0) {
        unsigned char *px = NULL;
        int bw = 0, bh = 0;
        if (!img_codec || !img_codec->decode || !img_codec->encode_png ||
            img_codec->decode(data, len, &px, &bw, &bh) != 0) {
            return set_why(why, cap, PIC_IMAGE_UNSUPPORTED, "BMP could not be converted to PNG", 0, 0);
        }
        if (!auto_resize || (bw <= PIC_IMAGE_RESIZE_MAX_DIM && bh <= PIC_IMAGE_RESIZE_MAX_DIM)) {
            unsigned char *png = NULL;
            size_t png_len = 0;
            if (img_codec->encode_png(px, bw, bh, &png, &png_len) == 0) {
                if (!auto_resize) {
                    free(px);
                    if (bw > PIC_IMAGE_MAX_SIDE || bh > PIC_IMAGE_MAX_SIDE) {
                        free(png);
                        return set_why(why, cap, PIC_IMAGE_TOO_LARGE, "%ldx%ld pixels; at most 8000 a side", bw, bh);
                    }
                    if (img_b64_len(png_len) >= PIC_IMAGE_MAX_BASE64) {
                        free(png);
                        return set_why(why, cap, PIC_IMAGE_TOO_LARGE, "over the 4.5MB inline limit", 0, 0);
                    }
                    out->mime = "image/png";
                    out->owned = png;
                    out->data = png;
                    out->len = png_len;
                    out->width = out->orig_width = bw;
                    out->height = out->orig_height = bh;
                    img_format_hint(out->hint, sizeof out->hint, "image/bmp", "image/png", bw, bh, bw, bh, 0);
                    return PIC_IMAGE_OK;
                }
                if (img_b64_len(png_len) < PIC_IMAGE_MAX_BASE64) {
                    free(px);
                    out->mime = "image/png";
                    out->owned = png;
                    out->data = png;
                    out->len = png_len;
                    out->width = out->orig_width = bw;
                    out->height = out->orig_height = bh;
                    img_format_hint(out->hint, sizeof out->hint, "image/bmp", "image/png", bw, bh, bw, bh, 0);
                    return PIC_IMAGE_OK;
                }
                free(png);
            } else if (!auto_resize) {
                free(px);
                return set_why(why, cap, PIC_IMAGE_UNSUPPORTED, "BMP could not be converted to PNG", 0, 0);
            }
        }
        if (!img_codec_full()) {
            free(px);
            return set_why(why, cap, PIC_IMAGE_TOO_LARGE, "could not be resized below the 4.5MB inline limit", 0, 0);
        }
        return img_resize_rgba(px, bw, bh, "image/bmp", out, why, cap);
    }
    if (rc != PIC_IMAGE_OK) {
        return rc;
    }

    if (!auto_resize) {
        rc = pic_image_fit(&img, why, cap);
        if (rc != PIC_IMAGE_OK) {
            return rc;
        }
        out->mime = img.mime;
        out->data = data;
        out->len = len;
        out->width = out->orig_width = img.width;
        out->height = out->orig_height = img.height;
        return PIC_IMAGE_OK;
    }

    {
        int is_exif_fmt = strcmp(img.mime, "image/jpeg") == 0 || strcmp(img.mime, "image/webp") == 0;
        int orient = (is_exif_fmt && img_codec && img_codec->exif_orientation) ? img_codec->exif_orientation(data, len) : 1;
        int fits_small = img.width <= PIC_IMAGE_RESIZE_MAX_DIM && img.height <= PIC_IMAGE_RESIZE_MAX_DIM &&
                         img_b64_len(len) < PIC_IMAGE_MAX_BASE64;
        if (fits_small && orient == 1) {
            out->mime = img.mime;
            out->data = data;
            out->len = len;
            out->width = out->orig_width = img.width;
            out->height = out->orig_height = img.height;
            return PIC_IMAGE_OK;
        }
        if (!img_codec_full()) {
            rc = pic_image_fit(&img, why, cap);
            if (rc != PIC_IMAGE_OK) {
                return rc;
            }
            out->mime = img.mime;
            out->data = data;
            out->len = len;
            out->width = out->orig_width = img.width;
            out->height = out->orig_height = img.height;
            return PIC_IMAGE_OK;
        }
        {
            unsigned char *px = NULL;
            int dw = 0, dh = 0;
            if (img_codec->decode(data, len, &px, &dw, &dh) != 0) {
                if (fits_small) {
                    /* e.g. lossy VP8 WebP within inline limits: pass through untouched */
                    out->mime = img.mime;
                    out->data = data;
                    out->len = len;
                    out->width = out->orig_width = img.width;
                    out->height = out->orig_height = img.height;
                    return PIC_IMAGE_OK;
                }
                return set_why(why, cap, PIC_IMAGE_TOO_LARGE, "could not be resized below the inline image size limit", 0, 0);
            }
            return img_resize_rgba(px, dw, dh, NULL, out, why, cap);
        }
    }
}

int pic_image_to_png_fit(const unsigned char *data, size_t len, int max_w, int max_h, unsigned char **out,
                         size_t *out_len, int *w, int *h) {
    unsigned char *px = NULL;
    int dw = 0, dh = 0, orig_w = 0, orig_h = 0;
    if (!data || !len || !out || !out_len || !img_codec || !img_codec->decode || !img_codec->encode_png) {
        return -1;
    }
    *out = NULL;
    *out_len = 0;
    if (img_codec->decode(data, len, &px, &dw, &dh) != 0) {
        return -1;
    }
    orig_w = dw;
    orig_h = dh;
    if (max_w > 0 && max_h > 0 && (dw > max_w || dh > max_h) && img_codec->scale) {
        double sx = (double)max_w / (double)dw;
        double sy = (double)max_h / (double)dh;
        double s = sx < sy ? sx : sy;
        int sw = (int)((double)dw * s + 0.5);
        int sh = (int)((double)dh * s + 0.5);
        unsigned char *scaled = NULL;
        if (sw < 1) {
            sw = 1;
        }
        if (sh < 1) {
            sh = 1;
        }
        if (sw > max_w) {
            sw = max_w;
        }
        if (sh > max_h) {
            sh = max_h;
        }
        if (img_codec->scale(px, dw, dh, sw, sh, &scaled) == 0 && scaled) {
            free(px);
            px = scaled;
            dw = sw;
            dh = sh;
        }
    }
    if (img_codec->encode_png(px, dw, dh, out, out_len) != 0) {
        free(px);
        *out = NULL;
        *out_len = 0;
        return -1;
    }
    free(px);
    if (w) {
        *w = orig_w;
    }
    if (h) {
        *h = orig_h;
    }
    return 0;
}

int pic_image_to_png(const unsigned char *data, size_t len, unsigned char **out, size_t *out_len, int *w, int *h) {
    return pic_image_to_png_fit(data, len, 0, 0, out, out_len, w, h);
}

const char *pic_image_note(int rc) {
    return rc == PIC_IMAGE_TOO_LARGE ? PIC_IMAGE_TOO_BIG : PIC_IMAGE_UNCONVERTIBLE;
}

static int img_append_str(char **buf, size_t *len, size_t *cap, const char *s) {
    size_t slen = strlen(s);
    if (*len + slen + 1 > *cap) {
        size_t ncap = *cap ? *cap : 256;
        char *p;
        while (ncap < *len + slen + 1) {
            ncap *= 2;
        }
        p = realloc(*buf, ncap);
        if (!p) {
            return -1;
        }
        *buf = p;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, slen + 1);
    *len += slen;
    return 0;
}

char *pic_image_prepare_ex(const char *text, pic_image *images, size_t *n, pic_image_prep *p, char *err,
                           size_t errcap) {
    size_t kept = 0, tlen = strlen(text), cap = tlen + 64, len = tlen, i;
    int noted = 0;
    char *out = NULL, why[160];

    if (p && p->block_images) {
        size_t had = *n;
        *n = 0;
        if (!had) {
            out = malloc(tlen + 1);
            if (!out) {
                (void)snprintf(err, errcap, "out of memory");
                return NULL;
            }
            memcpy(out, text, tlen + 1);
            return out;
        }
        {
            const char *sep = tlen ? "\n\n" : "";
            size_t need = tlen + strlen(sep) + strlen(PIC_IMAGE_BLOCKED) + 1;
            out = malloc(need);
            if (!out) {
                (void)snprintf(err, errcap, "out of memory");
                return NULL;
            }
            (void)snprintf(out, need, "%s%s%s", text, sep, PIC_IMAGE_BLOCKED);
            return out;
        }
    }

    if (!(out = malloc(cap))) {
        (void)snprintf(err, errcap, "out of memory");
        return NULL;
    }
    memcpy(out, text, tlen + 1);

    for (i = 0; i < *n; i++) {
        pic_image_result res;
        int rc = pic_image_process(images[i].data, images[i].len, images[i].mime, p ? p->auto_resize : 0, &res, why,
                                   sizeof why);
        if (rc == PIC_IMAGE_UNSUPPORTED) {
            if (img_append_str(&out, &len, &cap, noted++ ? "\n" : "\n\n") != 0 ||
                img_append_str(&out, &len, &cap, PIC_IMAGE_UNCONVERTIBLE) != 0) {
                (void)snprintf(err, errcap, "out of memory");
                goto fail;
            }
            continue;
        }
        if (rc != PIC_IMAGE_OK) {
            (void)snprintf(err, errcap, "image %zu: %s", i + 1, why);
            goto fail;
        }
        if (res.owned) {
            if (!p) {
                pic_image_result_free(&res);
                (void)snprintf(err, errcap, "image %zu: cannot hold converted image", i + 1);
                goto fail;
            }
            unsigned char **grown = realloc(p->owned, (p->nowned + 1) * sizeof *grown);
            if (!grown) {
                pic_image_result_free(&res);
                (void)snprintf(err, errcap, "out of memory");
                goto fail;
            }
            p->owned = grown;
            p->owned[p->nowned++] = res.owned;
            res.owned = NULL;
        }
        images[kept].mime = res.mime;
        images[kept].data = res.data;
        images[kept].len = res.len;
        images[kept].width = res.width;
        images[kept].height = res.height;
        kept++;
        if (res.hint[0]) {
            if (img_append_str(&out, &len, &cap, noted++ ? "\n" : (len ? "\n\n" : "")) != 0 ||
                img_append_str(&out, &len, &cap, res.hint) != 0) {
                (void)snprintf(err, errcap, "out of memory");
                goto fail;
            }
        }
    }
    *n = kept;
    return out;

fail:
    free(out);
    if (p) {
        pic_image_prep_free(p);
    }
    return NULL;
}

static const char img_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t pic_base64_encode(const unsigned char *in, size_t n, char *out) {
    size_t o = 0, i = 0;
    for (; i + 3 <= n; i += 3) {
        unsigned long v = (unsigned long)in[i] << 16 | (unsigned long)in[i + 1] << 8 | in[i + 2];
        out[o++] = img_b64[v >> 18 & 63];
        out[o++] = img_b64[v >> 12 & 63];
        out[o++] = img_b64[v >> 6 & 63];
        out[o++] = img_b64[v & 63];
    }
    if (i < n) {
        unsigned long v = (unsigned long)in[i] << 16 | (i + 1 < n ? (unsigned long)in[i + 1] << 8 : 0);
        out[o++] = img_b64[v >> 18 & 63];
        out[o++] = img_b64[v >> 12 & 63];
        out[o++] = i + 1 < n ? img_b64[v >> 6 & 63] : '=';
        out[o++] = '=';
    }
    out[o] = '\0';
    return o;
}

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    return c == '+' || c == '-' ? 62 : c == '/' || c == '_' ? 63 : -1;
}

size_t pic_base64_decode(const char *in, size_t n, unsigned char *out) {
    unsigned long acc = 0;
    size_t o = 0, k = 0, pad = 0;
    for (size_t i = 0; i < n; i++) {
        char c = in[i];
        int v;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        if (c == '=') {
            pad++;
            continue;
        }
        if (pad || (v = b64_value(c)) < 0) {
            return (size_t)-1; /* data after padding, or not base64 */
        }
        acc = acc << 6 | (unsigned long)v;
        if (++k == 4) {
            out[o++] = (unsigned char)(acc >> 16);
            out[o++] = (unsigned char)(acc >> 8);
            out[o++] = (unsigned char)acc;
            acc = 0;
            k = 0;
        }
    }
    if (k == 1 || pad > 2 || (pad > 0 && k + pad != 4)) {
        return (size_t)-1;
    }
    if (k == 2) {
        out[o++] = (unsigned char)(acc >> 4);
    } else if (k == 3) {
        out[o++] = (unsigned char)(acc >> 10);
        out[o++] = (unsigned char)(acc >> 2);
    }
    return o;
}
