/* Pure-C11 image decoder, scaler and encoder: PNG, JPEG (baseline, extended,
 * progressive, EXIF orientation), GIF (first frame), BMP, and WebP lossless
 * (VP8L); separable premultiplied-alpha Lanczos-3 / area scaler; PNG and
 * baseline YCbCr 4:2:0 JPEG encoders. Uses only libc, libm and vendored zlib. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include "image_codec.h"

#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "zlib.h"

/* ---- common helpers ------------------------------------------------------------------------- */

static int imgc_valid_dims(int w, int h) {
    return w > 0 && h > 0 && w <= PIC_IMAGE_CODEC_MAX_DIM && h <= PIC_IMAGE_CODEC_MAX_DIM &&
           (uint64_t)w * (uint64_t)h <= PIC_IMAGE_CODEC_MAX_PIXELS;
}

static unsigned char *imgc_alloc_rgba(int w, int h) {
    uint64_t bytes;
    if (!imgc_valid_dims(w, h)) {
        return NULL;
    }
    bytes = (uint64_t)w * (uint64_t)h * 4ULL;
    if (bytes > (uint64_t)SIZE_MAX) {
        return NULL;
    }
    return calloc((size_t)bytes, 1);
}

static uint16_t imgc_u16be(const unsigned char *b, size_t at) {
    return (uint16_t)(((unsigned)b[at] << 8) | (unsigned)b[at + 1]);
}

static uint32_t imgc_u32be(const unsigned char *b, size_t at) {
    return ((uint32_t)b[at] << 24) | ((uint32_t)b[at + 1] << 16) | ((uint32_t)b[at + 2] << 8) | (uint32_t)b[at + 3];
}

static uint16_t imgc_u16le(const unsigned char *b, size_t at) {
    return (uint16_t)((unsigned)b[at] | ((unsigned)b[at + 1] << 8));
}

static uint32_t imgc_u32le(const unsigned char *b, size_t at) {
    return (uint32_t)b[at] | ((uint32_t)b[at + 1] << 8) | ((uint32_t)b[at + 2] << 16) | ((uint32_t)b[at + 3] << 24);
}

static unsigned char imgc_clamp_u8(int v) { return (unsigned char)(v < 0 ? 0 : v > 255 ? 255 : v); }

typedef struct {
    unsigned char *d;
    size_t len, cap;
    int err;
} imgc_buf;

static int imgc_buf_reserve(imgc_buf *b, size_t extra) {
    size_t need, ncap;
    unsigned char *p;
    if (b->err) {
        return -1;
    }
    if (extra > SIZE_MAX - b->len) {
        b->err = 1;
        return -1;
    }
    need = b->len + extra;
    if (need <= b->cap) {
        return 0;
    }
    ncap = b->cap ? b->cap : 4096;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    p = realloc(b->d, ncap);
    if (!p) {
        b->err = 1;
        return -1;
    }
    b->d = p;
    b->cap = ncap;
    return 0;
}

static void imgc_buf_put(imgc_buf *b, unsigned char v) {
    if (imgc_buf_reserve(b, 1) == 0) {
        b->d[b->len++] = v;
    }
}

static void imgc_buf_write(imgc_buf *b, const void *src, size_t n) {
    if (n > 0 && imgc_buf_reserve(b, n) == 0) {
        memcpy(b->d + b->len, src, n);
        b->len += n;
    }
}

static void imgc_buf_be16(imgc_buf *b, uint16_t v) {
    unsigned char t[2];
    t[0] = (unsigned char)(v >> 8);
    t[1] = (unsigned char)v;
    imgc_buf_write(b, t, 2);
}

static void imgc_buf_be32(imgc_buf *b, uint32_t v) {
    unsigned char t[4];
    t[0] = (unsigned char)(v >> 24);
    t[1] = (unsigned char)(v >> 16);
    t[2] = (unsigned char)(v >> 8);
    t[3] = (unsigned char)v;
    imgc_buf_write(b, t, 4);
}

void pic_rgba_free(pic_rgba *img) {
    if (img) {
        free(img->px);
        img->px = NULL;
        img->w = img->h = 0;
    }
}

/* ---- EXIF orientation ----------------------------------------------------------------------- */

static int imgc_has_exif_hdr(const unsigned char *b, size_t len, size_t off) {
    return off + 6 <= len && b[off] == 'E' && b[off + 1] == 'x' && b[off + 2] == 'i' && b[off + 3] == 'f' &&
           b[off + 4] == 0 && b[off + 5] == 0;
}

static int imgc_read_tiff_orient(const unsigned char *b, size_t len, size_t tiff) {
    int le;
    uint32_t ifd_off;
    size_t ifd;
    uint16_t count, i;
    if (tiff + 8 > len) {
        return 1;
    }
    if (b[tiff] == 'I' && b[tiff + 1] == 'I') {
        le = 1;
    } else if (b[tiff] == 'M' && b[tiff + 1] == 'M') {
        le = 0;
    } else {
        return 1;
    }
    ifd_off = le ? imgc_u32le(b, tiff + 4) : imgc_u32be(b, tiff + 4);
    if ((uint64_t)ifd_off > (uint64_t)(len - tiff)) {
        return 1;
    }
    ifd = tiff + (size_t)ifd_off;
    if (ifd + 2 > len) {
        return 1;
    }
    count = le ? imgc_u16le(b, ifd) : imgc_u16be(b, ifd);
    for (i = 0; i < count; i++) {
        size_t ent = ifd + 2 + (size_t)i * 12;
        uint16_t tag, val;
        if (ent + 12 > len) {
            return 1;
        }
        tag = le ? imgc_u16le(b, ent) : imgc_u16be(b, ent);
        if (tag == 0x0112) {
            val = le ? imgc_u16le(b, ent + 8) : imgc_u16be(b, ent + 8);
            return (val >= 1 && val <= 8) ? (int)val : 1;
        }
    }
    return 1;
}

int pic_image_exif_orientation(const unsigned char *data, size_t len) {
    if (!data || len < 4) {
        return 1;
    }
    if (data[0] == 0xff && data[1] == 0xd8) {
        size_t off = 2;
        while (off + 2 <= len) {
            unsigned m;
            uint16_t slen;
            if (data[off] != 0xff) {
                break;
            }
            m = data[off + 1];
            if (m == 0xff) {
                off++;
                continue;
            }
            if (m == 0xd9 || m == 0xda) {
                break;
            }
            if (m == 0x01 || (m >= 0xd0 && m <= 0xd7)) {
                off += 2;
                continue;
            }
            if (off + 4 > len) {
                break;
            }
            slen = imgc_u16be(data, off + 2);
            if (slen < 2 || off + 2 + (size_t)slen > len) {
                break;
            }
            if (m == 0xe1 && imgc_has_exif_hdr(data, off + 2 + (size_t)slen, off + 4)) {
                return imgc_read_tiff_orient(data, off + 2 + (size_t)slen, off + 10);
            }
            off += 2 + (size_t)slen;
        }
    } else if (len >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) {
        size_t off = 12;
        while (off + 8 <= len) {
            uint32_t csz = imgc_u32le(data, off + 4);
            size_t dstart = off + 8;
            if ((uint64_t)csz > (uint64_t)(len - dstart)) {
                break;
            }
            if (memcmp(data + off, "EXIF", 4) == 0) {
                size_t tiff = (csz >= 6 && imgc_has_exif_hdr(data, dstart + csz, dstart)) ? dstart + 6 : dstart;
                return imgc_read_tiff_orient(data, dstart + csz, tiff);
            }
            off = dstart + (size_t)csz + (csz & 1U);
        }
    }
    return 1;
}

static int imgc_apply_exif(pic_rgba *img, int orient) {
    int w = img->w, h = img->h, nw, nh, x, y;
    unsigned char *dst;
    if (orient <= 1 || orient > 8) {
        return 0;
    }
    nw = (orient >= 5) ? h : w;
    nh = (orient >= 5) ? w : h;
    dst = imgc_alloc_rgba(nw, nh);
    if (!dst) {
        return -1;
    }
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            int dx = x, dy = y;
            size_t si, di;
            switch (orient) {
            case 2: dx = w - 1 - x; dy = y; break;
            case 3: dx = w - 1 - x; dy = h - 1 - y; break;
            case 4: dx = x; dy = h - 1 - y; break;
            case 5: dx = y; dy = x; break;
            case 6: dx = h - 1 - y; dy = x; break;
            case 7: dx = h - 1 - y; dy = w - 1 - x; break;
            case 8: dx = y; dy = w - 1 - x; break;
            default: break;
            }
            si = ((size_t)y * (size_t)w + (size_t)x) * 4;
            di = ((size_t)dy * (size_t)nw + (size_t)dx) * 4;
            memcpy(dst + di, img->px + si, 4);
        }
    }
    free(img->px);
    img->px = dst;
    img->w = nw;
    img->h = nh;
    return 0;
}

/* ---- PNG decoder ---------------------------------------------------------------------------- */

static unsigned char imgc_paeth(unsigned char a, unsigned char b, unsigned char c) {
    int p = (int)a + (int)b - (int)c;
    int pa = p > (int)a ? p - (int)a : (int)a - p;
    int pb = p > (int)b ? p - (int)b : (int)b - p;
    int pc = p > (int)c ? p - (int)c : (int)c - p;
    if (pa <= pb && pa <= pc) {
        return a;
    }
    return pb <= pc ? b : c;
}

static int imgc_png_unfilter(unsigned char *raw, int h, size_t rowbytes, size_t bpp) {
    size_t stride = 1 + rowbytes;
    int y;
    for (y = 0; y < h; y++) {
        unsigned char *row = raw + (size_t)y * stride;
        unsigned char *prev = y > 0 ? row - stride + 1 : NULL;
        unsigned char filt = row[0];
        unsigned char *cur = row + 1;
        size_t i;
        if (filt == 0) {
            continue;
        } else if (filt == 1) {
            for (i = bpp; i < rowbytes; i++) {
                cur[i] = (unsigned char)(cur[i] + cur[i - bpp]);
            }
        } else if (filt == 2) {
            if (prev) {
                for (i = 0; i < rowbytes; i++) {
                    cur[i] = (unsigned char)(cur[i] + prev[i]);
                }
            }
        } else if (filt == 3) {
            for (i = 0; i < rowbytes; i++) {
                unsigned a = i >= bpp ? cur[i - bpp] : 0U;
                unsigned b = prev ? prev[i] : 0U;
                cur[i] = (unsigned char)(cur[i] + ((a + b) >> 1));
            }
        } else if (filt == 4) {
            for (i = 0; i < rowbytes; i++) {
                unsigned char a = i >= bpp ? cur[i - bpp] : 0;
                unsigned char b = prev ? prev[i] : 0;
                unsigned char c = (prev && i >= bpp) ? prev[i - bpp] : 0;
                cur[i] = (unsigned char)(cur[i] + imgc_paeth(a, b, c));
            }
        } else {
            return -1;
        }
    }
    return 0;
}

static unsigned char imgc_scale_bits(unsigned v, int depth) {
    if (depth == 1) {
        return v ? 255 : 0;
    }
    if (depth == 2) {
        return (unsigned char)(v * 85U);
    }
    if (depth == 4) {
        return (unsigned char)(v * 17U);
    }
    return (unsigned char)v;
}

typedef struct {
    unsigned char plte[256][3];
    unsigned char trns_a[256];
    int plte_n;
    int has_trns;
    uint16_t trns_rgb[3];
    int depth, color;
} imgc_png_fmt;

static int imgc_png_expand_pass(const unsigned char *raw, int pw, int ph, int full_w, int xoff, int xstep, int yoff,
                                int ystep, size_t rowbytes, const imgc_png_fmt *f, unsigned char *rgba) {
    size_t stride = 1 + rowbytes;
    int y, x;
    for (y = 0; y < ph; y++) {
        const unsigned char *s = raw + (size_t)y * stride + 1;
        int dy = yoff + y * ystep;
        for (x = 0; x < pw; x++) {
            int dx = xoff + x * xstep;
            unsigned char *d = rgba + ((size_t)dy * (size_t)full_w + (size_t)dx) * 4;
            if (f->color == 0) {
                unsigned v;
                unsigned char g, a = 255;
                if (f->depth < 8) {
                    int ppb = 8 / f->depth;
                    int shift = (ppb - 1 - (x % ppb)) * f->depth;
                    unsigned mask = (1U << f->depth) - 1U;
                    v = ((unsigned)s[x / ppb] >> shift) & mask;
                    g = imgc_scale_bits(v, f->depth);
                } else if (f->depth == 8) {
                    v = s[x];
                    g = (unsigned char)v;
                } else {
                    v = imgc_u16be(s, (size_t)x * 2);
                    g = (unsigned char)(v >> 8);
                }
                if (f->has_trns && v == f->trns_rgb[0]) {
                    a = 0;
                }
                d[0] = d[1] = d[2] = g;
                d[3] = a;
            } else if (f->color == 2) {
                unsigned r, g, b;
                unsigned char a = 255;
                if (f->depth == 8) {
                    r = s[(size_t)x * 3];
                    g = s[(size_t)x * 3 + 1];
                    b = s[(size_t)x * 3 + 2];
                    d[0] = (unsigned char)r;
                    d[1] = (unsigned char)g;
                    d[2] = (unsigned char)b;
                } else {
                    r = imgc_u16be(s, (size_t)x * 6);
                    g = imgc_u16be(s, (size_t)x * 6 + 2);
                    b = imgc_u16be(s, (size_t)x * 6 + 4);
                    d[0] = (unsigned char)(r >> 8);
                    d[1] = (unsigned char)(g >> 8);
                    d[2] = (unsigned char)(b >> 8);
                }
                if (f->has_trns && r == f->trns_rgb[0] && g == f->trns_rgb[1] && b == f->trns_rgb[2]) {
                    a = 0;
                }
                d[3] = a;
            } else if (f->color == 3) {
                unsigned idx;
                if (f->depth < 8) {
                    int ppb = 8 / f->depth;
                    int shift = (ppb - 1 - (x % ppb)) * f->depth;
                    unsigned mask = (1U << f->depth) - 1U;
                    idx = ((unsigned)s[x / ppb] >> shift) & mask;
                } else {
                    idx = s[x];
                }
                if ((int)idx >= f->plte_n) {
                    return -1;
                }
                d[0] = f->plte[idx][0];
                d[1] = f->plte[idx][1];
                d[2] = f->plte[idx][2];
                d[3] = f->trns_a[idx];
            } else if (f->color == 4) {
                unsigned char g, a;
                if (f->depth == 8) {
                    g = s[(size_t)x * 2];
                    a = s[(size_t)x * 2 + 1];
                } else {
                    g = s[(size_t)x * 4];
                    a = s[(size_t)x * 4 + 2];
                }
                d[0] = d[1] = d[2] = g;
                d[3] = a;
            } else {
                if (f->depth == 8) {
                    memcpy(d, s + (size_t)x * 4, 4);
                } else {
                    d[0] = s[(size_t)x * 8];
                    d[1] = s[(size_t)x * 8 + 2];
                    d[2] = s[(size_t)x * 8 + 4];
                    d[3] = s[(size_t)x * 8 + 6];
                }
            }
        }
    }
    return 0;
}

static int imgc_decode_png(const unsigned char *data, size_t len, pic_rgba *out) {
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    static const int a7_xoff[7] = {0, 4, 0, 2, 0, 1, 0};
    static const int a7_xstep[7] = {8, 8, 4, 4, 2, 2, 1};
    static const int a7_yoff[7] = {0, 0, 4, 0, 2, 0, 1};
    static const int a7_ystep[7] = {8, 8, 8, 4, 4, 2, 2};
    uint32_t uw, uh;
    int w, h, depth, color, comp, filt, interlace, nchan, bits_pp, seen_idat = 0;
    size_t bpp_bytes, pos, expected = 0;
    imgc_png_fmt fmt;
    unsigned char *raw = NULL, *rgba = NULL;
    z_stream zs;
    int zinit = 0, zrc = Z_OK;

    if (len < 33 || memcmp(data, sig, 8) != 0 || imgc_u32be(data, 8) != 13 || memcmp(data + 12, "IHDR", 4) != 0 ||
        (uint32_t)crc32(0L, data + 12, 17) != imgc_u32be(data, 29)) {
        return -1;
    }
    uw = imgc_u32be(data, 16);
    uh = imgc_u32be(data, 20);
    if (uw > PIC_IMAGE_CODEC_MAX_DIM || uh > PIC_IMAGE_CODEC_MAX_DIM || !imgc_valid_dims((int)uw, (int)uh)) {
        return -1;
    }
    w = (int)uw;
    h = (int)uh;
    depth = data[24];
    color = data[25];
    comp = data[26];
    filt = data[27];
    interlace = data[28];
    if (comp != 0 || filt != 0 || (interlace != 0 && interlace != 1)) {
        return -1;
    }
    if (color == 0 && (depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16)) {
        nchan = 1;
    } else if (color == 2 && (depth == 8 || depth == 16)) {
        nchan = 3;
    } else if (color == 3 && (depth == 1 || depth == 2 || depth == 4 || depth == 8)) {
        nchan = 1;
    } else if (color == 4 && (depth == 8 || depth == 16)) {
        nchan = 2;
    } else if (color == 6 && (depth == 8 || depth == 16)) {
        nchan = 4;
    } else {
        return -1;
    }

    memset(&fmt, 0, sizeof fmt);
    memset(fmt.trns_a, 255, sizeof fmt.trns_a);
    fmt.depth = depth;
    fmt.color = color;

    bits_pp = nchan * depth;
    bpp_bytes = (size_t)((bits_pp + 7) / 8);

    if (interlace == 0) {
        uint64_t rb = ((uint64_t)w * (uint64_t)bits_pp + 7ULL) / 8ULL;
        uint64_t tot = (uint64_t)h * (rb + 1U);
        if (tot > (uint64_t)UINT_MAX || tot > (uint64_t)SIZE_MAX) {
            return -1;
        }
        expected = (size_t)tot;
    } else {
        uint64_t tot = 0;
        int p;
        for (p = 0; p < 7; p++) {
            int pw = (w - a7_xoff[p] + a7_xstep[p] - 1) / a7_xstep[p];
            int ph = (h - a7_yoff[p] + a7_ystep[p] - 1) / a7_ystep[p];
            if (pw > 0 && ph > 0) {
                uint64_t rb = ((uint64_t)pw * (uint64_t)bits_pp + 7ULL) / 8ULL;
                tot += (uint64_t)ph * (rb + 1U);
            }
        }
        if (tot > (uint64_t)UINT_MAX || tot > (uint64_t)SIZE_MAX) {
            return -1;
        }
        expected = (size_t)tot;
    }

    raw = malloc(expected ? expected : 1);
    if (!raw) {
        return -1;
    }
    memset(&zs, 0, sizeof zs);
    if (inflateInit(&zs) != Z_OK) {
        free(raw);
        return -1;
    }
    zinit = 1;
    zs.next_out = raw;
    zs.avail_out = (uInt)expected;

    pos = 33;
    while (pos + 12 <= len) {
        uint32_t clen = imgc_u32be(data, pos);
        const unsigned char *ctype = data + pos + 4;
        const unsigned char *cdata = data + pos + 8;
        if ((uint64_t)clen > (uint64_t)(len - pos - 12)) {
            goto fail;
        }
        if (memcmp(ctype, "acTL", 4) == 0 && !seen_idat) {
            goto fail; /* animated PNG rejected */
        } else if (memcmp(ctype, "PLTE", 4) == 0) {
            if (clen == 0 || clen % 3 != 0 || clen / 3 > 256) {
                goto fail;
            }
            fmt.plte_n = (int)(clen / 3);
            for (int i = 0; i < fmt.plte_n; i++) {
                fmt.plte[i][0] = cdata[i * 3];
                fmt.plte[i][1] = cdata[i * 3 + 1];
                fmt.plte[i][2] = cdata[i * 3 + 2];
            }
        } else if (memcmp(ctype, "tRNS", 4) == 0) {
            if (color == 0 && clen == 2) {
                fmt.trns_rgb[0] = imgc_u16be(cdata, 0);
                fmt.has_trns = 1;
            } else if (color == 2 && clen == 6) {
                fmt.trns_rgb[0] = imgc_u16be(cdata, 0);
                fmt.trns_rgb[1] = imgc_u16be(cdata, 2);
                fmt.trns_rgb[2] = imgc_u16be(cdata, 4);
                fmt.has_trns = 1;
            } else if (color == 3 && clen <= 256) {
                memcpy(fmt.trns_a, cdata, clen);
                fmt.has_trns = 1;
            }
        } else if (memcmp(ctype, "IDAT", 4) == 0) {
            size_t rem = clen;
            const unsigned char *in = cdata;
            unsigned char probe = 0;
            seen_idat = 1;
            while (rem > 0 && zrc != Z_STREAM_END) {
                uInt chunk = rem > (size_t)UINT_MAX ? UINT_MAX : (uInt)rem;
                int probing = (zs.avail_out == 0);
                if (probing) {
                    zs.next_out = &probe;
                    zs.avail_out = 1;
                }
                zs.next_in = (Bytef *)(uintptr_t)in;
                zs.avail_in = chunk;
                zrc = inflate(&zs, Z_NO_FLUSH);
                if (zrc != Z_OK && zrc != Z_STREAM_END) {
                    goto fail;
                }
                if (probing) {
                    if (zs.avail_out == 0 || (zs.avail_in == chunk && zrc != Z_STREAM_END)) {
                        goto fail; /* zip-bomb or stalled stream past exact expected size */
                    }
                    zs.avail_out = 0;
                }
                in += chunk - zs.avail_in;
                rem -= chunk - zs.avail_in;
            }
        } else if (memcmp(ctype, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + (size_t)clen;
    }

    if (!seen_idat || (color == 3 && fmt.plte_n == 0)) {
        goto fail;
    }
    if (zrc != Z_STREAM_END) {
        unsigned char probe = 0;
        if (zs.avail_out == 0) {
            zs.next_out = &probe;
            zs.avail_out = 1;
        }
        zs.next_in = NULL;
        zs.avail_in = 0;
        zrc = inflate(&zs, Z_FINISH);
    }
    if (zrc != Z_STREAM_END || zs.total_out != (uLong)expected) {
        goto fail;
    }
    inflateEnd(&zs);
    zinit = 0;

    rgba = imgc_alloc_rgba(w, h);
    if (!rgba) {
        goto fail;
    }
    if (interlace == 0) {
        size_t rb = (size_t)(((uint64_t)w * (uint64_t)bits_pp + 7ULL) / 8ULL);
        if (imgc_png_unfilter(raw, h, rb, bpp_bytes) != 0 ||
            imgc_png_expand_pass(raw, w, h, w, 0, 1, 0, 1, rb, &fmt, rgba) != 0) {
            goto fail;
        }
    } else {
        size_t off = 0;
        int p;
        for (p = 0; p < 7; p++) {
            int pw = (w - a7_xoff[p] + a7_xstep[p] - 1) / a7_xstep[p];
            int ph = (h - a7_yoff[p] + a7_ystep[p] - 1) / a7_ystep[p];
            if (pw > 0 && ph > 0) {
                size_t rb = (size_t)(((uint64_t)pw * (uint64_t)bits_pp + 7ULL) / 8ULL);
                if (imgc_png_unfilter(raw + off, ph, rb, bpp_bytes) != 0 ||
                    imgc_png_expand_pass(raw + off, pw, ph, w, a7_xoff[p], a7_xstep[p], a7_yoff[p], a7_ystep[p], rb,
                                         &fmt, rgba) != 0) {
                    goto fail;
                }
                off += (size_t)ph * (1 + rb);
            }
        }
    }
    free(raw);
    out->px = rgba;
    out->w = w;
    out->h = h;
    return 0;

fail:
    if (zinit) {
        inflateEnd(&zs);
    }
    free(raw);
    free(rgba);
    return -1;
}

/* ---- JPEG decoder (SOF0 baseline, SOF1 extended, SOF2 progressive) -------------------------- */

static const unsigned char imgc_zigzag[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

typedef struct {
    int valid;
    int maxcode[17];
    int valoffset[17];
    unsigned char symbols[256];
    int fast_sym[256];
    unsigned char fast_len[256];
} imgc_jpg_huff;

typedef struct {
    int id, h, v, tq;
    int td, ta;
    int64_t dc_pred;
    int bx, by;
    int16_t *coeff;
} imgc_jpg_comp;

typedef struct {
    const unsigned char *data;
    size_t len, pos;
    uint32_t bitbuf;
    int bitcnt;
    int marker;
    int eof_bytes;
    int err;
} imgc_jpg_bits;

static int imgc_jpg_build_huff(imgc_jpg_huff *h, const unsigned char counts[16], const unsigned char *syms, int total) {
    int code = 0, k = 0, bits, i;
    memset(h, 0, sizeof *h);
    if (total < 0 || total > 256) {
        return -1;
    }
    memcpy(h->symbols, syms, (size_t)total);
    for (bits = 1; bits <= 16; bits++) {
        h->valoffset[bits] = k - code;
        for (i = 0; i < counts[bits - 1]; i++) {
            if (code >= (1 << bits)) {
                return -1;
            }
            if (bits <= 8) {
                int pad = 8 - bits;
                int base = code << pad;
                int rep = 1 << pad;
                int j;
                for (j = 0; j < rep; j++) {
                    h->fast_sym[base + j] = syms[k];
                    h->fast_len[base + j] = (unsigned char)bits;
                }
            }
            code++;
            k++;
        }
        h->maxcode[bits] = code;
        code <<= 1;
    }
    h->valid = 1;
    return 0;
}

static void imgc_jpg_refill(imgc_jpg_bits *bs) {
    while (bs->bitcnt <= 24) {
        unsigned char c = 0;
        if (bs->marker == 0 && bs->pos < bs->len) {
            c = bs->data[bs->pos++];
            if (c == 0xff) {
                while (bs->pos < bs->len && bs->data[bs->pos] == 0xff) {
                    bs->pos++;
                }
                if (bs->pos >= bs->len) {
                    bs->marker = 0xd9;
                    c = 0;
                    bs->eof_bytes++;
                } else if (bs->data[bs->pos] == 0x00) {
                    bs->pos++;
                } else {
                    bs->marker = bs->data[bs->pos];
                    bs->pos--; /* point back at 0xff before marker */
                    c = 0;
                    bs->eof_bytes++;
                }
            }
        } else {
            bs->eof_bytes++;
            if (bs->eof_bytes > 8) {
                bs->err = 1;
            }
        }
        bs->bitbuf |= (uint32_t)c << (24 - bs->bitcnt);
        bs->bitcnt += 8;
    }
}

static int imgc_jpg_get_bits(imgc_jpg_bits *bs, int n) {
    int v;
    if (n == 0) {
        return 0;
    }
    if (bs->bitcnt < n) {
        imgc_jpg_refill(bs);
    }
    v = (int)(bs->bitbuf >> (32 - n));
    bs->bitbuf <<= n;
    bs->bitcnt -= n;
    return v;
}

static int imgc_jpg_extend(int v, int s) {
    if (s <= 0) {
        return 0;
    }
    return v < (1 << (s - 1)) ? v - ((1 << s) - 1) : v;
}

static int imgc_jpg_huff_dec(imgc_jpg_bits *bs, const imgc_jpg_huff *h) {
    unsigned idx;
    int bits, code;
    if (!h->valid) {
        bs->err = 1;
        return -1;
    }
    if (bs->bitcnt < 16) {
        imgc_jpg_refill(bs);
    }
    idx = bs->bitbuf >> 24;
    if (h->fast_len[idx]) {
        int fl = h->fast_len[idx];
        bs->bitbuf <<= fl;
        bs->bitcnt -= fl;
        return h->fast_sym[idx];
    }
    code = 0;
    for (bits = 1; bits <= 16; bits++) {
        code = (code << 1) | (int)(bs->bitbuf >> 31);
        bs->bitbuf <<= 1;
        bs->bitcnt--;
        if (code < h->maxcode[bits]) {
            int si = code + h->valoffset[bits];
            if (si < 0 || si >= 256) {
                bs->err = 1;
                return -1;
            }
            return h->symbols[si];
        }
    }
    bs->err = 1;
    return -1;
}

static void imgc_jpg_reset_rst(imgc_jpg_bits *bs, imgc_jpg_comp *comps, int ncomp, int *eobrun) {
    int i;
    for (i = 0; i < ncomp; i++) {
        comps[i].dc_pred = 0;
    }
    *eobrun = 0;
    bs->bitbuf = 0;
    bs->bitcnt = 0;
    bs->eof_bytes = 0;
    if (bs->marker >= 0xd0 && bs->marker <= 0xd7) {
        if (bs->pos + 2 <= bs->len && bs->data[bs->pos] == 0xff && bs->data[bs->pos + 1] == (unsigned char)bs->marker) {
            bs->pos += 2;
        }
        bs->marker = 0;
        return;
    }
    while (bs->pos + 1 < bs->len) {
        if (bs->data[bs->pos] == 0xff) {
            size_t p = bs->pos + 1;
            while (p < bs->len && bs->data[p] == 0xff) {
                p++;
            }
            if (p < bs->len && bs->data[p] >= 0xd0 && bs->data[p] <= 0xd7) {
                bs->pos = p + 1;
                bs->marker = 0;
                return;
            }
            if (p < bs->len && bs->data[p] != 0x00) {
                bs->pos = p - 1;
                bs->marker = bs->data[p];
                return;
            }
        }
        bs->pos++;
    }
}

/* Compile-time 8x8 DCT/IDCT basis matrix: C[u][x] = alpha(u) * cos((2x+1)*u*pi/16). */
static const double imgc_dct_c[8][8] = {
    {0.35355339059327373, 0.35355339059327373, 0.35355339059327373, 0.35355339059327373, 0.35355339059327373, 0.35355339059327373, 0.35355339059327373, 0.35355339059327373},
    {0.49039264020161522, 0.41573480615127262, 0.27778511650980114, 0.097545161008064166, -0.097545161008064096, -0.27778511650980098, -0.41573480615127267, -0.49039264020161522},
    {0.46193976625564337, 0.19134171618254492, -0.19134171618254486, -0.46193976625564337, -0.46193976625564342, -0.19134171618254517, 0.191341716182545, 0.46193976625564326},
    {0.41573480615127262, -0.097545161008064096, -0.49039264020161522, -0.27778511650980109, 0.27778511650980092, 0.49039264020161522, 0.097545161008064388, -0.41573480615127256},
    {0.35355339059327379, -0.35355339059327373, -0.35355339059327384, 0.35355339059327368, 0.35355339059327384, -0.35355339059327334, -0.35355339059327362, 0.35355339059327329},
    {0.27778511650980114, -0.49039264020161522, 0.097545161008064152, 0.41573480615127273, -0.41573480615127256, -0.097545161008064013, 0.49039264020161533, -0.27778511650980076},
    {0.19134171618254492, -0.46193976625564342, 0.46193976625564326, -0.19134171618254495, -0.19134171618254528, 0.46193976625564337, -0.4619397662556432, 0.19134171618254478},
    {0.097545161008064166, -0.27778511650980109, 0.41573480615127273, -0.49039264020161533, 0.49039264020161522, -0.41573480615127251, 0.27778511650980076, -0.097545161008064291},
};

static void imgc_idct_8x8(const int16_t coeff[64], const uint16_t qt[64], unsigned char out[64]) {
    double tmp[64];
    int i, j, k;
    for (i = 0; i < 8; i++) {
        const int row = i * 8;
        int any_ac = 0;
        for (k = 1; k < 8; k++) {
            if (coeff[row + k] != 0) {
                any_ac = 1;
                break;
            }
        }
        if (!any_ac) {
            double v = (double)coeff[row] * (double)qt[row] * imgc_dct_c[0][0];
            for (j = 0; j < 8; j++) {
                tmp[row + j] = v;
            }
        } else {
            double d[8];
            for (k = 0; k < 8; k++) {
                d[k] = (double)coeff[row + k] * (double)qt[row + k];
            }
            for (j = 0; j < 8; j++) {
                double s = 0.0;
                for (k = 0; k < 8; k++) {
                    s += d[k] * imgc_dct_c[k][j];
                }
                tmp[row + j] = s;
            }
        }
    }
    for (j = 0; j < 8; j++) {
        for (i = 0; i < 8; i++) {
            double s = 0.0;
            int iv;
            for (k = 0; k < 8; k++) {
                s += tmp[k * 8 + j] * imgc_dct_c[k][i];
            }
            iv = (int)floor(s + 128.5);
            out[i * 8 + j] = imgc_clamp_u8(iv);
        }
    }
}

static int imgc_jpg_dec_block_seq(imgc_jpg_bits *bs, int16_t blk[64], imgc_jpg_comp *c, const imgc_jpg_huff *dc_h,
                                  const imgc_jpg_huff *ac_h) {
    int s = imgc_jpg_huff_dec(bs, dc_h);
    int k = 1;
    if (s < 0 || s > 11) {
        return -1;
    }
    c->dc_pred += (int64_t)imgc_jpg_extend(imgc_jpg_get_bits(bs, s), s);
    if (c->dc_pred < -32768 || c->dc_pred > 32767) {
        return -1;
    }
    blk[0] = (int16_t)c->dc_pred;
    while (k < 64) {
        int rs = imgc_jpg_huff_dec(bs, ac_h);
        int r, sz;
        if (rs < 0) {
            return -1;
        }
        r = rs >> 4;
        sz = rs & 0x0f;
        if (sz == 0) {
            if (r == 15) {
                k += 16;
                continue;
            }
            break;
        }
        if (sz > 10) {
            return -1;
        }
        k += r;
        if (k >= 64) {
            return -1;
        }
        blk[imgc_zigzag[k]] = (int16_t)imgc_jpg_extend(imgc_jpg_get_bits(bs, sz), sz);
        k++;
    }
    return bs->err ? -1 : 0;
}

static int imgc_jpg_dec_dc_first(imgc_jpg_bits *bs, int16_t blk[64], imgc_jpg_comp *c, const imgc_jpg_huff *dc_h,
                                 int al) {
    int s = imgc_jpg_huff_dec(bs, dc_h);
    if (s < 0 || s > 11) {
        return -1;
    }
    c->dc_pred += (int64_t)imgc_jpg_extend(imgc_jpg_get_bits(bs, s), s);
    if (c->dc_pred < -32768 || c->dc_pred > 32767) {
        return -1;
    }
    blk[0] = (int16_t)((uint32_t)(int32_t)c->dc_pred << al);
    return bs->err ? -1 : 0;
}

static int imgc_jpg_dec_dc_refine(imgc_jpg_bits *bs, int16_t blk[64], int al) {
    if (imgc_jpg_get_bits(bs, 1)) {
        blk[0] = (int16_t)((unsigned)blk[0] | (1U << al));
    }
    return bs->err ? -1 : 0;
}

static int imgc_jpg_dec_ac_first(imgc_jpg_bits *bs, int16_t blk[64], const imgc_jpg_huff *ac_h, int ss, int se, int al,
                                 int *eobrun) {
    int k = ss;
    if (*eobrun > 0) {
        (*eobrun)--;
        return 0;
    }
    while (k <= se) {
        int rs = imgc_jpg_huff_dec(bs, ac_h);
        int r, s, v;
        if (rs < 0) {
            return -1;
        }
        r = rs >> 4;
        s = rs & 0x0f;
        if (s == 0) {
            if (r == 15) {
                k += 16;
                continue;
            }
            *eobrun = (1 << r) + imgc_jpg_get_bits(bs, r) - 1;
            break;
        }
        if (s > 10) {
            return -1;
        }
        k += r;
        if (k > se) {
            return -1;
        }
        v = imgc_jpg_extend(imgc_jpg_get_bits(bs, s), s);
        blk[imgc_zigzag[k]] = (int16_t)((unsigned)v << al);
        k++;
    }
    return bs->err ? -1 : 0;
}

static int imgc_jpg_dec_ac_refine(imgc_jpg_bits *bs, int16_t blk[64], const imgc_jpg_huff *ac_h, int ss, int se, int al,
                                  int *eobrun) {
    int p1 = 1 << al, m1 = -p1;
    int k = ss;
    if (*eobrun > 0) {
        for (; k <= se; k++) {
            int16_t *p = &blk[imgc_zigzag[k]];
            if (*p != 0 && imgc_jpg_get_bits(bs, 1)) {
                *p = (int16_t)(*p > 0 ? *p + p1 : *p + m1);
            }
        }
        (*eobrun)--;
        return bs->err ? -1 : 0;
    }
    while (k <= se) {
        int rs = imgc_jpg_huff_dec(bs, ac_h);
        int r, s, val = 0;
        if (rs < 0) {
            return -1;
        }
        r = rs >> 4;
        s = rs & 0x0f;
        if (s == 0) {
            if (r != 15) {
                *eobrun = (1 << r) + imgc_jpg_get_bits(bs, r);
                for (; k <= se; k++) {
                    int16_t *p = &blk[imgc_zigzag[k]];
                    if (*p != 0 && imgc_jpg_get_bits(bs, 1)) {
                        *p = (int16_t)(*p > 0 ? *p + p1 : *p + m1);
                    }
                }
                (*eobrun)--;
                return bs->err ? -1 : 0;
            }
        } else if (s == 1) {
            val = imgc_jpg_get_bits(bs, 1) ? p1 : m1;
        } else {
            return -1;
        }
        while (k <= se) {
            int16_t *p = &blk[imgc_zigzag[k]];
            if (*p != 0) {
                if (imgc_jpg_get_bits(bs, 1)) {
                    *p = (int16_t)(*p > 0 ? *p + p1 : *p + m1);
                }
            } else {
                if (r == 0) {
                    break;
                }
                r--;
            }
            k++;
        }
        if (val != 0) {
            if (k > se) {
                return -1;
            }
            blk[imgc_zigzag[k]] = (int16_t)val;
        }
        k++;
    }
    return bs->err ? -1 : 0;
}

static int imgc_decode_jpeg(const unsigned char *data, size_t len, pic_rgba *out) {
    uint16_t qtab[4][64];
    int qvalid[4] = {0, 0, 0, 0};
    imgc_jpg_huff huff[2][4];
    imgc_jpg_comp comps[3];
    int ncomp = 0, w = 0, h = 0, max_h = 1, max_v = 1, mcu_x = 0, mcu_y = 0;
    int progressive = 0, seen_sof = 0, seen_sos = 0, restart_int = 0;
    int adobe_transform = -1;
    size_t pos = 2;
    unsigned char *planes[3] = {NULL, NULL, NULL};
    unsigned char *rgba = NULL;
    int i, orient;

    if (len < 4 || data[0] != 0xff || data[1] != 0xd8) {
        return -1;
    }
    memset(qtab, 0, sizeof qtab);
    memset(huff, 0, sizeof huff);
    memset(comps, 0, sizeof comps);

    while (pos + 2 <= len) {
        unsigned m;
        uint16_t slen;
        size_t sstart, send;
        if (data[pos] != 0xff) {
            goto fail;
        }
        while (pos < len && data[pos] == 0xff) {
            pos++;
        }
        if (pos >= len) {
            break;
        }
        m = data[pos++];
        if (m == 0xd9) {
            break; /* EOI */
        }
        if (m == 0x01 || (m >= 0xd0 && m <= 0xd7)) {
            continue;
        }
        if (pos + 2 > len) {
            goto fail;
        }
        slen = imgc_u16be(data, pos);
        if (slen < 2 || pos + (size_t)slen > len) {
            goto fail;
        }
        sstart = pos + 2;
        send = pos + (size_t)slen;
        pos = send;

        if (m == 0xee && slen >= 14 && memcmp(data + sstart, "Adobe", 5) == 0) {
            adobe_transform = data[sstart + 11];
        } else if (m == 0xdb) { /* DQT */
            size_t p = sstart;
            while (p < send) {
                int pq = data[p] >> 4;
                int tq = data[p] & 0x0f;
                p++;
                if (tq > 3 || (pq != 0 && pq != 1)) {
                    goto fail;
                }
                if (p + (size_t)(pq ? 128 : 64) > send) {
                    goto fail;
                }
                for (i = 0; i < 64; i++) {
                    qtab[tq][imgc_zigzag[i]] = pq ? imgc_u16be(data, p + (size_t)i * 2) : data[p + (size_t)i];
                }
                qvalid[tq] = 1;
                p += (size_t)(pq ? 128 : 64);
            }
        } else if (m == 0xc4) { /* DHT */
            size_t p = sstart;
            while (p < send) {
                int tc, th, total = 0;
                const unsigned char *cnt;
                if (p + 17 > send) {
                    goto fail;
                }
                tc = data[p] >> 4;
                th = data[p] & 0x0f;
                cnt = data + p + 1;
                p += 17;
                if (tc > 1 || th > 3) {
                    goto fail;
                }
                for (i = 0; i < 16; i++) {
                    total += cnt[i];
                }
                if (total > 256 || p + (size_t)total > send) {
                    goto fail;
                }
                if (imgc_jpg_build_huff(&huff[tc][th], cnt, data + p, total) != 0) {
                    goto fail;
                }
                p += (size_t)total;
            }
        } else if (m == 0xdd) { /* DRI */
            if (slen != 4) {
                goto fail;
            }
            restart_int = imgc_u16be(data, sstart);
        } else if (m == 0xc0 || m == 0xc1 || m == 0xc2) {
            uint64_t total_blocks = 0;
            if (seen_sof || slen < 8) {
                goto fail;
            }
            if (data[sstart] != 8) {
                goto fail; /* only 8-bit sample precision */
            }
            h = imgc_u16be(data, sstart + 1);
            w = imgc_u16be(data, sstart + 3);
            ncomp = data[sstart + 5];
            if (!imgc_valid_dims(w, h) || (ncomp != 1 && ncomp != 3) || slen != 8 + ncomp * 3) {
                goto fail;
            }
            progressive = (m == 0xc2);
            max_h = max_v = 1;
            for (i = 0; i < ncomp; i++) {
                size_t cp = sstart + 6 + (size_t)i * 3;
                comps[i].id = data[cp];
                comps[i].h = data[cp + 1] >> 4;
                comps[i].v = data[cp + 1] & 0x0f;
                comps[i].tq = data[cp + 2];
                if (comps[i].h < 1 || comps[i].h > 4 || comps[i].v < 1 || comps[i].v > 4 || comps[i].tq > 3) {
                    goto fail;
                }
                if (comps[i].h > max_h) {
                    max_h = comps[i].h;
                }
                if (comps[i].v > max_v) {
                    max_v = comps[i].v;
                }
            }
            mcu_x = (w + max_h * 8 - 1) / (max_h * 8);
            mcu_y = (h + max_v * 8 - 1) / (max_v * 8);
            for (i = 0; i < ncomp; i++) {
                uint64_t blks;
                comps[i].bx = mcu_x * comps[i].h;
                comps[i].by = mcu_y * comps[i].v;
                blks = (uint64_t)comps[i].bx * (uint64_t)comps[i].by;
                total_blocks += blks;
                if (total_blocks > (PIC_IMAGE_CODEC_MAX_PIXELS / 16ULL) + 4096ULL) {
                    goto fail;
                }
                if (progressive) {
                    if (blks > SIZE_MAX / (64 * sizeof(int16_t))) {
                        goto fail;
                    }
                    comps[i].coeff = calloc((size_t)blks * 64, sizeof(int16_t));
                    if (!comps[i].coeff) {
                        goto fail;
                    }
                } else {
                    uint64_t pbytes = (uint64_t)comps[i].bx * 8U * (uint64_t)comps[i].by * 8U;
                    if (pbytes > (uint64_t)SIZE_MAX) {
                        goto fail;
                    }
                    planes[i] = calloc((size_t)pbytes, 1);
                    if (!planes[i]) {
                        goto fail;
                    }
                }
            }
            seen_sof = 1;
        } else if (m == 0xda) { /* SOS */
            int ns, ss, se, ah, al, scan_idx[3], eobrun = 0, todo;
            imgc_jpg_bits bs;
            if (!seen_sof || slen < 6) {
                goto fail;
            }
            ns = data[sstart];
            if (ns < 1 || ns > ncomp || slen != 6 + ns * 2) {
                goto fail;
            }
            for (i = 0; i < ns; i++) {
                int cid = data[sstart + 1 + (size_t)i * 2];
                int tda = data[sstart + 2 + (size_t)i * 2];
                int found = -1, j;
                for (j = 0; j < ncomp; j++) {
                    if (comps[j].id == cid) {
                        found = j;
                        break;
                    }
                }
                if (found < 0 || (tda >> 4) > 3 || (tda & 0x0f) > 3) {
                    goto fail;
                }
                scan_idx[i] = found;
                comps[found].td = tda >> 4;
                comps[found].ta = tda & 0x0f;
                comps[found].dc_pred = 0;
            }
            ss = data[sstart + 1 + (size_t)ns * 2];
            se = data[sstart + 2 + (size_t)ns * 2];
            ah = data[sstart + 3 + (size_t)ns * 2] >> 4;
            al = data[sstart + 3 + (size_t)ns * 2] & 0x0f;
            if (ss > se || se > 63 || ah > 13 || al > 13) {
                goto fail;
            }
            if (!progressive && (ss != 0 || se != 63 || ah != 0 || al != 0)) {
                goto fail;
            }
            if (progressive && ss > 0 && ns != 1) {
                goto fail;
            }

            memset(&bs, 0, sizeof bs);
            bs.data = data;
            bs.len = len;
            bs.pos = pos;
            todo = restart_int;
            seen_sos = 1;

            if (!progressive) {
                int my, mx;
                for (i = 0; i < ns; i++) {
                    if (!qvalid[comps[scan_idx[i]].tq]) {
                        goto fail;
                    }
                }
                if (ns == 1) {
                    imgc_jpg_comp *c = &comps[scan_idx[0]];
                    int bw = (w * c->h + max_h - 1) / max_h;
                    int bh = (h * c->v + max_v - 1) / max_v;
                    int nb_x = (bw + 7) / 8, nb_y = (bh + 7) / 8;
                    int by, bx;
                    for (by = 0; by < nb_y; by++) {
                        for (bx = 0; bx < nb_x; bx++) {
                            int16_t blk[64];
                            unsigned char px8[64];
                            int r;
                            memset(blk, 0, sizeof blk);
                            if (imgc_jpg_dec_block_seq(&bs, blk, c, &huff[0][c->td], &huff[1][c->ta]) != 0) {
                                goto fail;
                            }
                            imgc_idct_8x8(blk, qtab[c->tq], px8);
                            for (r = 0; r < 8; r++) {
                                memcpy(planes[scan_idx[0]] + ((size_t)(by * 8 + r) * (size_t)c->bx * 8 + (size_t)bx * 8),
                                       px8 + r * 8, 8);
                            }
                            if (restart_int && --todo == 0 && (by + 1 < nb_y || bx + 1 < nb_x)) {
                                imgc_jpg_reset_rst(&bs, comps, ncomp, &eobrun);
                                todo = restart_int;
                            }
                        }
                    }
                } else {
                    for (my = 0; my < mcu_y; my++) {
                        for (mx = 0; mx < mcu_x; mx++) {
                            int si;
                            for (si = 0; si < ns; si++) {
                                int ci = scan_idx[si];
                                imgc_jpg_comp *c = &comps[ci];
                                int v, u;
                                for (v = 0; v < c->v; v++) {
                                    for (u = 0; u < c->h; u++) {
                                        int16_t blk[64];
                                        unsigned char px8[64];
                                        int bx = mx * c->h + u, by = my * c->v + v, r;
                                        memset(blk, 0, sizeof blk);
                                        if (imgc_jpg_dec_block_seq(&bs, blk, c, &huff[0][c->td], &huff[1][c->ta]) != 0) {
                                            goto fail;
                                        }
                                        imgc_idct_8x8(blk, qtab[c->tq], px8);
                                        for (r = 0; r < 8; r++) {
                                            memcpy(planes[ci] +
                                                       ((size_t)(by * 8 + r) * (size_t)c->bx * 8 + (size_t)bx * 8),
                                                   px8 + r * 8, 8);
                                        }
                                    }
                                }
                            }
                            if (restart_int && --todo == 0 && (my + 1 < mcu_y || mx + 1 < mcu_x)) {
                                imgc_jpg_reset_rst(&bs, comps, ncomp, &eobrun);
                                todo = restart_int;
                            }
                        }
                    }
                }
            } else if (ns == 1) {
                imgc_jpg_comp *c = &comps[scan_idx[0]];
                int bw = (w * c->h + max_h - 1) / max_h;
                int bh = (h * c->v + max_v - 1) / max_v;
                int nb_x = (bw + 7) / 8, nb_y = (bh + 7) / 8;
                int by, bx;
                for (by = 0; by < nb_y; by++) {
                    for (bx = 0; bx < nb_x; bx++) {
                        int16_t *blk = c->coeff + ((size_t)by * (size_t)c->bx + (size_t)bx) * 64;
                        int rc;
                        if (ss == 0) {
                            rc = ah == 0 ? imgc_jpg_dec_dc_first(&bs, blk, c, &huff[0][c->td], al)
                                         : imgc_jpg_dec_dc_refine(&bs, blk, al);
                        } else {
                            rc = ah == 0 ? imgc_jpg_dec_ac_first(&bs, blk, &huff[1][c->ta], ss, se, al, &eobrun)
                                         : imgc_jpg_dec_ac_refine(&bs, blk, &huff[1][c->ta], ss, se, al, &eobrun);
                        }
                        if (rc != 0) {
                            goto fail;
                        }
                        if (restart_int && --todo == 0 && (by + 1 < nb_y || bx + 1 < nb_x)) {
                            imgc_jpg_reset_rst(&bs, comps, ncomp, &eobrun);
                            todo = restart_int;
                        }
                    }
                }
            } else {
                int my, mx;
                if (ss != 0 || se != 0) {
                    goto fail;
                }
                for (my = 0; my < mcu_y; my++) {
                    for (mx = 0; mx < mcu_x; mx++) {
                        int si;
                        for (si = 0; si < ns; si++) {
                            imgc_jpg_comp *c = &comps[scan_idx[si]];
                            int v, u;
                            for (v = 0; v < c->v; v++) {
                                for (u = 0; u < c->h; u++) {
                                    int bx = mx * c->h + u, by = my * c->v + v;
                                    int16_t *blk = c->coeff + ((size_t)by * (size_t)c->bx + (size_t)bx) * 64;
                                    int rc = ah == 0 ? imgc_jpg_dec_dc_first(&bs, blk, c, &huff[0][c->td], al)
                                                     : imgc_jpg_dec_dc_refine(&bs, blk, al);
                                    if (rc != 0) {
                                        goto fail;
                                    }
                                }
                            }
                        }
                        if (restart_int && --todo == 0 && (my + 1 < mcu_y || mx + 1 < mcu_x)) {
                            imgc_jpg_reset_rst(&bs, comps, ncomp, &eobrun);
                            todo = restart_int;
                        }
                    }
                }
            }

            /* Advance pos to the next marker after entropy-coded data. */
            pos = bs.pos;
            while (pos + 1 < len) {
                if (data[pos] == 0xff && data[pos + 1] != 0x00 && data[pos + 1] != 0xff) {
                    if (data[pos + 1] >= 0xd0 && data[pos + 1] <= 0xd7) {
                        pos += 2;
                        continue;
                    }
                    break;
                }
                pos++;
            }
        } else if (m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) {
            goto fail; /* unsupported SOF (arithmetic / lossless / hierarchical) */
        }
    }

    if (!seen_sof || !seen_sos) {
        goto fail;
    }
    if (progressive) {
        for (i = 0; i < ncomp; i++) {
            uint64_t pbytes = (uint64_t)comps[i].bx * 8U * (uint64_t)comps[i].by * 8U;
            int by, bx;
            if (!qvalid[comps[i].tq] || pbytes > (uint64_t)SIZE_MAX) {
                goto fail;
            }
            planes[i] = calloc((size_t)pbytes, 1);
            if (!planes[i]) {
                goto fail;
            }
            for (by = 0; by < comps[i].by; by++) {
                for (bx = 0; bx < comps[i].bx; bx++) {
                    unsigned char px8[64];
                    int r;
                    imgc_idct_8x8(comps[i].coeff + ((size_t)by * (size_t)comps[i].bx + (size_t)bx) * 64,
                                  qtab[comps[i].tq], px8);
                    for (r = 0; r < 8; r++) {
                        memcpy(planes[i] + ((size_t)(by * 8 + r) * (size_t)comps[i].bx * 8 + (size_t)bx * 8),
                               px8 + r * 8, 8);
                    }
                }
            }
        }
    }

    rgba = imgc_alloc_rgba(w, h);
    if (!rgba) {
        goto fail;
    }
    {
        int is_rgb = (ncomp == 3) && (adobe_transform == 0 ||
                                      (comps[0].id == 'R' && comps[1].id == 'G' && comps[2].id == 'B'));
        int y, x;
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                unsigned char *d = rgba + ((size_t)y * (size_t)w + (size_t)x) * 4;
                if (ncomp == 1) {
                    unsigned char g = planes[0][(size_t)y * (size_t)comps[0].bx * 8 + (size_t)x];
                    d[0] = d[1] = d[2] = g;
                    d[3] = 255;
                } else {
                    int c0 = planes[0][(size_t)(y * comps[0].v / max_v) * (size_t)comps[0].bx * 8 +
                                       (size_t)(x * comps[0].h / max_h)];
                    int c1 = planes[1][(size_t)(y * comps[1].v / max_v) * (size_t)comps[1].bx * 8 +
                                       (size_t)(x * comps[1].h / max_h)];
                    int c2 = planes[2][(size_t)(y * comps[2].v / max_v) * (size_t)comps[2].bx * 8 +
                                       (size_t)(x * comps[2].h / max_h)];
                    if (is_rgb) {
                        d[0] = (unsigned char)c0;
                        d[1] = (unsigned char)c1;
                        d[2] = (unsigned char)c2;
                    } else {
                        int cb = c1 - 128, cr = c2 - 128;
                        int r = c0 + ((91881 * cr + 32768) >> 16);
                        int g = c0 - ((22554 * cb + 46802 * cr + 32768) >> 16);
                        int b = c0 + ((116130 * cb + 32768) >> 16);
                        d[0] = imgc_clamp_u8(r);
                        d[1] = imgc_clamp_u8(g);
                        d[2] = imgc_clamp_u8(b);
                    }
                    d[3] = 255;
                }
            }
        }
    }

    for (i = 0; i < 3; i++) {
        free(comps[i].coeff);
        free(planes[i]);
    }
    out->px = rgba;
    out->w = w;
    out->h = h;
    orient = pic_image_exif_orientation(data, len);
    if (orient > 1 && imgc_apply_exif(out, orient) != 0) {
        pic_rgba_free(out);
        return -1;
    }
    return 0;

fail:
    for (i = 0; i < 3; i++) {
        free(comps[i].coeff);
        free(planes[i]);
    }
    free(rgba);
    return -1;
}

/* ---- GIF first-frame decoder ---------------------------------------------------------------- */

static int imgc_gif_skip_subblocks(const unsigned char *data, size_t len, size_t *pos) {
    while (*pos < len) {
        size_t sz = data[(*pos)++];
        if (sz == 0) {
            return 0;
        }
        if (sz > len - *pos) {
            return -1;
        }
        *pos += sz;
    }
    return -1;
}

static int imgc_decode_gif(const unsigned char *data, size_t len, pic_rgba *out) {
    int w, h, gct_flag, gct_size = 0, bg_idx;
    unsigned char gct[256][3];
    size_t pos = 13;
    int has_trans = 0, trans_idx = -1;
    unsigned char *rgba = NULL;

    if (len < 14 || (memcmp(data, "GIF87a", 6) != 0 && memcmp(data, "GIF89a", 6) != 0)) {
        return -1;
    }
    w = (int)imgc_u16le(data, 6);
    h = (int)imgc_u16le(data, 8);
    if (!imgc_valid_dims(w, h)) {
        return -1;
    }
    gct_flag = (data[10] & 0x80) != 0;
    bg_idx = data[11];
    memset(gct, 0, sizeof gct);
    if (gct_flag) {
        gct_size = 1 << ((data[10] & 7) + 1);
        if ((size_t)gct_size * 3 > len - pos) {
            return -1;
        }
        memcpy(gct, data + pos, (size_t)gct_size * 3);
        pos += (size_t)gct_size * 3;
    }

    while (pos < len) {
        unsigned char intro = data[pos++];
        if (intro == 0x3b) {
            break; /* trailer without image */
        }
        if (intro == 0x21) { /* extension */
            unsigned char label;
            if (pos >= len) {
                return -1;
            }
            label = data[pos++];
            if (label == 0xf9) {
                if (pos < len && data[pos] >= 4 && pos + 1 + data[pos] <= len) {
                    has_trans = (data[pos + 1] & 1) != 0;
                    trans_idx = data[pos + 4];
                }
            }
            if (imgc_gif_skip_subblocks(data, len, &pos) != 0) {
                return -1;
            }
        } else if (intro == 0x2c) { /* image descriptor */
            int ix, iy, iw, ih, flags, lct_flag, interlaced, ct_size, min_cs;
            unsigned char lct[256][3];
            const unsigned char (*ct)[3];
            uint16_t prefix[4096];
            unsigned char suffix[4096], stack[4096];
            int clear, eoi, next_code, code_size, prev = -1, first_char = 0;
            uint32_t bitbuf = 0;
            int bitcnt = 0;
            size_t sub_rem = 0;
            int px_x = 0, px_y = 0, pass = 0;
            static const int il_start[4] = {0, 4, 2, 1};
            static const int il_step[4] = {8, 8, 4, 2};
            size_t i;

            if (pos + 10 > len) {
                return -1;
            }
            ix = (int)imgc_u16le(data, pos);
            iy = (int)imgc_u16le(data, pos + 2);
            iw = (int)imgc_u16le(data, pos + 4);
            ih = (int)imgc_u16le(data, pos + 6);
            flags = data[pos + 8];
            pos += 9;
            if (!imgc_valid_dims(iw, ih)) {
                return -1;
            }
            lct_flag = (flags & 0x80) != 0;
            interlaced = (flags & 0x40) != 0;
            if (lct_flag) {
                ct_size = 1 << ((flags & 7) + 1);
                if ((size_t)ct_size * 3 > len - pos) {
                    return -1;
                }
                memcpy(lct, data + pos, (size_t)ct_size * 3);
                pos += (size_t)ct_size * 3;
                ct = (const unsigned char (*)[3])lct;
            } else if (gct_flag) {
                ct_size = gct_size;
                ct = (const unsigned char (*)[3])gct;
            } else {
                return -1;
            }
            if (pos >= len) {
                return -1;
            }
            min_cs = data[pos++];
            if (min_cs < 2 || min_cs > 8) {
                return -1;
            }
            rgba = imgc_alloc_rgba(w, h);
            if (!rgba) {
                return -1;
            }
            if (!has_trans && gct_flag && bg_idx < gct_size) {
                size_t total = (size_t)w * (size_t)h;
                for (i = 0; i < total; i++) {
                    rgba[i * 4] = gct[bg_idx][0];
                    rgba[i * 4 + 1] = gct[bg_idx][1];
                    rgba[i * 4 + 2] = gct[bg_idx][2];
                    rgba[i * 4 + 3] = 255;
                }
            }
            clear = 1 << min_cs;
            eoi = clear + 1;
            next_code = eoi + 1;
            code_size = min_cs + 1;
            for (i = 0; i < (size_t)clear; i++) {
                prefix[i] = 0;
                suffix[i] = (unsigned char)i;
            }

            while (px_y < ih) {
                int code, sp = 0, cur;
                while (bitcnt < code_size) {
                    if (sub_rem == 0) {
                        if (pos >= len) {
                            goto gif_done;
                        }
                        sub_rem = data[pos++];
                        if (sub_rem == 0) {
                            goto gif_done;
                        }
                        if (sub_rem > len - pos) {
                            goto fail;
                        }
                    }
                    bitbuf |= (uint32_t)data[pos++] << bitcnt;
                    bitcnt += 8;
                    sub_rem--;
                }
                code = (int)(bitbuf & ((1U << code_size) - 1U));
                bitbuf >>= code_size;
                bitcnt -= code_size;

                if (code == clear) {
                    next_code = eoi + 1;
                    code_size = min_cs + 1;
                    prev = -1;
                    continue;
                }
                if (code == eoi) {
                    break;
                }
                if (code > next_code || (prev < 0 && code >= clear)) {
                    goto fail;
                }
                cur = code;
                if (cur == next_code) {
                    stack[sp++] = (unsigned char)first_char;
                    cur = prev;
                }
                while (cur >= clear) {
                    if (sp >= 4096) {
                        goto fail;
                    }
                    stack[sp++] = suffix[cur];
                    cur = prefix[cur];
                }
                first_char = suffix[cur];
                if (sp >= 4096) {
                    goto fail;
                }
                stack[sp++] = (unsigned char)first_char;

                if (prev >= 0 && next_code < 4096) {
                    prefix[next_code] = (uint16_t)prev;
                    suffix[next_code] = (unsigned char)first_char;
                    next_code++;
                    if (next_code == (1 << code_size) && code_size < 12) {
                        code_size++;
                    }
                }
                prev = code;

                while (sp > 0 && px_y < ih) {
                    unsigned char idx = stack[--sp];
                    int dx = ix + px_x;
                    int dy = iy + px_y;
                    if (dx >= 0 && dx < w && dy >= 0 && dy < h) {
                        unsigned char *d = rgba + ((size_t)dy * (size_t)w + (size_t)dx) * 4;
                        if (has_trans && idx == trans_idx) {
                            d[0] = d[1] = d[2] = d[3] = 0;
                        } else if ((int)idx < ct_size) {
                            d[0] = ct[idx][0];
                            d[1] = ct[idx][1];
                            d[2] = ct[idx][2];
                            d[3] = 255;
                        }
                    }
                    if (++px_x == iw) {
                        px_x = 0;
                        if (!interlaced) {
                            px_y++;
                        } else {
                            px_y += il_step[pass];
                            while (px_y >= ih && pass < 3) {
                                pass++;
                                px_y = il_start[pass];
                            }
                        }
                    }
                }
            }
        gif_done:
            out->px = rgba;
            out->w = w;
            out->h = h;
            return 0;
        } else {
            return -1;
        }
    }

fail:
    free(rgba);
    return -1;
}

/* ---- BMP decoder ---------------------------------------------------------------------------- */

static unsigned char imgc_mask_chan(uint32_t px, uint32_t mask) {
    unsigned shift = 0, bits = 0;
    uint32_t m = mask, v;
    if (mask == 0) {
        return 0;
    }
    while ((m & 1U) == 0) {
        m >>= 1;
        shift++;
    }
    while ((m & 1U) != 0) {
        m >>= 1;
        bits++;
    }
    if (bits == 0) {
        return 0;
    }
    v = (px & mask) >> shift;
    if (bits >= 8) {
        return (unsigned char)(v >> (bits - 8));
    }
    return (unsigned char)((v * 255U + ((1U << bits) - 1U) / 2U) / ((1U << bits) - 1U));
}

static int imgc_decode_bmp(const unsigned char *data, size_t len, pic_rgba *out) {
    uint32_t offset, dib, comp = 0, clr_used = 0;
    uint32_t rm = 0, gm = 0, bm = 0, am = 0;
    int w, h, top_down = 0, planes, bpp, y, x;
    unsigned char pal[256][4];
    int pal_n = 0;
    uint64_t stride;
    unsigned char *rgba = NULL;
    int any_alpha = 0;

    if (len < 26 || data[0] != 'B' || data[1] != 'M') {
        return -1;
    }
    offset = imgc_u32le(data, 10);
    dib = imgc_u32le(data, 14);
    if (dib != 12 && dib != 40 && dib != 52 && dib != 56 && dib != 108 && dib != 124) {
        return -1;
    }
    if ((uint64_t)14 + (uint64_t)dib > (uint64_t)len || (uint64_t)offset > (uint64_t)len) {
        return -1;
    }
    if (dib == 12) {
        w = (int)imgc_u16le(data, 18);
        h = (int)imgc_u16le(data, 20);
        planes = (int)imgc_u16le(data, 22);
        bpp = (int)imgc_u16le(data, 24);
    } else {
        int32_t sw = (int32_t)imgc_u32le(data, 18);
        int32_t sh = (int32_t)imgc_u32le(data, 22);
        if (sw <= 0 || sh == 0 || sh == INT32_MIN) {
            return -1;
        }
        w = (int)sw;
        if (sh < 0) {
            top_down = 1;
            h = (int)(-sh);
        } else {
            h = (int)sh;
        }
        planes = (int)imgc_u16le(data, 26);
        bpp = (int)imgc_u16le(data, 28);
        comp = imgc_u32le(data, 30);
        clr_used = imgc_u32le(data, 46);
    }
    if (planes != 1 || !imgc_valid_dims(w, h)) {
        return -1;
    }
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) {
        return -1;
    }
    if (comp != 0 && !(comp == 3 && (bpp == 16 || bpp == 32))) {
        return -1;
    }

    memset(pal, 0, sizeof pal);
    if (bpp <= 8) {
        size_t pal_off = 14 + (size_t)dib;
        size_t esz = dib == 12 ? 3 : 4;
        uint32_t want = clr_used ? clr_used : (1U << bpp);
        uint32_t i;
        if (want > 256) {
            want = 256;
        }
        if (pal_off > offset || (uint64_t)want * esz > (uint64_t)(len - pal_off)) {
            return -1;
        }
        pal_n = (int)want;
        for (i = 0; i < want; i++) {
            pal[i][0] = data[pal_off + i * esz + 2];
            pal[i][1] = data[pal_off + i * esz + 1];
            pal[i][2] = data[pal_off + i * esz];
            pal[i][3] = 255;
        }
    } else if (comp == 3) {
        size_t moff = 14 + 40;
        if (moff + 12 > len) {
            return -1;
        }
        rm = imgc_u32le(data, moff);
        gm = imgc_u32le(data, moff + 4);
        bm = imgc_u32le(data, moff + 8);
        if (dib >= 56 && moff + 16 <= len) {
            am = imgc_u32le(data, moff + 12);
        }
    } else if (bpp == 16) {
        rm = 0x7c00U;
        gm = 0x03e0U;
        bm = 0x001fU;
    } else if (bpp == 32) {
        rm = 0x00ff0000U;
        gm = 0x0000ff00U;
        bm = 0x000000ffU;
        am = 0xff000000U;
    }

    stride = (((uint64_t)w * (uint64_t)bpp + 31ULL) / 32ULL) * 4ULL;
    if (stride * (uint64_t)h > (uint64_t)(len - offset)) {
        return -1;
    }

    rgba = imgc_alloc_rgba(w, h);
    if (!rgba) {
        return -1;
    }
    for (y = 0; y < h; y++) {
        int dy = top_down ? y : (h - 1 - y);
        const unsigned char *s = data + offset + (size_t)y * (size_t)stride;
        unsigned char *row = rgba + (size_t)dy * (size_t)w * 4;
        for (x = 0; x < w; x++) {
            unsigned char *d = row + (size_t)x * 4;
            if (bpp <= 8) {
                int ppb = 8 / bpp;
                int shift = (ppb - 1 - (x % ppb)) * bpp;
                unsigned idx = ((unsigned)s[x / ppb] >> shift) & ((1U << bpp) - 1U);
                if ((int)idx >= pal_n) {
                    free(rgba);
                    return -1;
                }
                memcpy(d, pal[idx], 4);
            } else if (bpp == 16) {
                uint32_t v = imgc_u16le(s, (size_t)x * 2);
                d[0] = imgc_mask_chan(v, rm);
                d[1] = imgc_mask_chan(v, gm);
                d[2] = imgc_mask_chan(v, bm);
                d[3] = am ? imgc_mask_chan(v, am) : 255;
                if (am && d[3] != 0) {
                    any_alpha = 1;
                }
            } else if (bpp == 24) {
                d[0] = s[(size_t)x * 3 + 2];
                d[1] = s[(size_t)x * 3 + 1];
                d[2] = s[(size_t)x * 3];
                d[3] = 255;
            } else {
                uint32_t v = imgc_u32le(s, (size_t)x * 4);
                d[0] = imgc_mask_chan(v, rm);
                d[1] = imgc_mask_chan(v, gm);
                d[2] = imgc_mask_chan(v, bm);
                d[3] = am ? imgc_mask_chan(v, am) : 255;
                if (am && d[3] != 0) {
                    any_alpha = 1;
                }
            }
        }
    }
    if ((bpp == 32 || (bpp == 16 && am)) && am && !any_alpha) {
        size_t i, tot = (size_t)w * (size_t)h;
        for (i = 0; i < tot; i++) {
            rgba[i * 4 + 3] = 255;
        }
    }
    out->px = rgba;
    out->w = w;
    out->h = h;
    return 0;
}

/* ---- WebP lossless (VP8L) decoder ----------------------------------------------------------- */

typedef struct {
    const unsigned char *data;
    size_t len, pos;
    uint64_t bits;
    int nbits;
    int err;
} imgc_vp8l_br;

static void imgc_vp8l_fill(imgc_vp8l_br *br) {
    while (br->nbits <= 56 && br->pos < br->len) {
        br->bits |= (uint64_t)br->data[br->pos++] << br->nbits;
        br->nbits += 8;
    }
}

static uint32_t imgc_vp8l_read(imgc_vp8l_br *br, int n) {
    uint32_t v;
    if (n == 0) {
        return 0;
    }
    if (br->nbits < n) {
        imgc_vp8l_fill(br);
    }
    if (br->nbits < n) {
        br->err = 1;
        return 0;
    }
    v = (uint32_t)(br->bits & ((1ULL << n) - 1ULL));
    br->bits >>= n;
    br->nbits -= n;
    return v;
}

#define IMGC_VP8L_MAX_BITS 15
typedef struct {
    int nsyms;
    int single_sym;
    uint16_t *sym;
    unsigned char *len;
    int count[IMGC_VP8L_MAX_BITS + 1];
    int first_code[IMGC_VP8L_MAX_BITS + 1];
    int first_sym[IMGC_VP8L_MAX_BITS + 1];
    uint16_t fast_sym[256];
    unsigned char fast_len[256];
} imgc_vp8l_huff;

static void imgc_vp8l_huff_free(imgc_vp8l_huff *h) {
    free(h->sym);
    free(h->len);
    memset(h, 0, sizeof *h);
}

static int imgc_vp8l_huff_build(imgc_vp8l_huff *h, const unsigned char *lens, int alphabet) {
    int i, b, code, offs[IMGC_VP8L_MAX_BITS + 1], nonzero = 0, last = 0, sum = 0;
    memset(h, 0, sizeof *h);
    for (i = 0; i < alphabet; i++) {
        if (lens[i] > IMGC_VP8L_MAX_BITS) {
            return -1;
        }
        if (lens[i] > 0) {
            h->count[lens[i]]++;
            nonzero++;
            last = i;
        }
    }
    if (nonzero == 0) {
        h->nsyms = 1;
        h->single_sym = 0;
        return 0;
    }
    if (nonzero == 1) {
        h->nsyms = 1;
        h->single_sym = last;
        return 0;
    }
    for (b = 1; b <= IMGC_VP8L_MAX_BITS; b++) {
        sum += h->count[b] << (IMGC_VP8L_MAX_BITS - b);
    }
    if (sum != (1 << IMGC_VP8L_MAX_BITS)) {
        return -1;
    }
    h->nsyms = nonzero;
    h->sym = malloc((size_t)nonzero * sizeof(uint16_t));
    h->len = malloc((size_t)nonzero);
    if (!h->sym || !h->len) {
        imgc_vp8l_huff_free(h);
        return -1;
    }
    code = 0;
    offs[1] = 0;
    for (b = 1; b <= IMGC_VP8L_MAX_BITS; b++) {
        h->first_code[b] = code;
        h->first_sym[b] = offs[b];
        if (b < IMGC_VP8L_MAX_BITS) {
            offs[b + 1] = offs[b] + h->count[b];
        }
        code = (code + h->count[b]) << 1;
    }
    for (i = 0; i < alphabet; i++) {
        int l = lens[i];
        if (l > 0) {
            int idx = offs[l]++;
            h->sym[idx] = (uint16_t)i;
            h->len[idx] = (unsigned char)l;
            if (l <= 8) {
                int c = h->first_code[l] + (idx - h->first_sym[l]);
                int rev = 0, k;
                for (k = 0; k < l; k++) {
                    rev = (rev << 1) | ((c >> k) & 1);
                }
                for (k = rev; k < 256; k += (1 << l)) {
                    h->fast_sym[k] = (uint16_t)i;
                    h->fast_len[k] = (unsigned char)l;
                }
            }
        }
    }
    return 0;
}

static int imgc_vp8l_huff_dec(imgc_vp8l_br *br, const imgc_vp8l_huff *h) {
    int code = 0, b;
    if (h->nsyms == 1) {
        return h->single_sym;
    }
    if (br->nbits < 15) {
        imgc_vp8l_fill(br);
    }
    {
        unsigned low = (unsigned)(br->bits & 0xffU);
        if (h->fast_len[low] && br->nbits >= h->fast_len[low]) {
            int fl = h->fast_len[low];
            br->bits >>= fl;
            br->nbits -= fl;
            return h->fast_sym[low];
        }
    }
    for (b = 1; b <= IMGC_VP8L_MAX_BITS; b++) {
        if (br->nbits < 1) {
            imgc_vp8l_fill(br);
            if (br->nbits < 1) {
                br->err = 1;
                return -1;
            }
        }
        code = (code << 1) | (int)(br->bits & 1U);
        br->bits >>= 1;
        br->nbits--;
        if (code - h->first_code[b] < h->count[b]) {
            return h->sym[h->first_sym[b] + (code - h->first_code[b])];
        }
    }
    br->err = 1;
    return -1;
}

static int imgc_vp8l_read_huff(imgc_vp8l_br *br, imgc_vp8l_huff *h, int alphabet) {
    static const unsigned char cl_order[19] = {17, 18, 0, 1, 2, 3, 4, 5, 16, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    unsigned char *lens = NULL;
    int simple;
    if (alphabet <= 0 || alphabet > 256 + 24 + 2048) {
        return -1;
    }
    simple = (int)imgc_vp8l_read(br, 1);
    if (br->err) {
        return -1;
    }
    lens = calloc((size_t)alphabet, 1);
    if (!lens) {
        return -1;
    }
    if (simple) {
        int nsym = (int)imgc_vp8l_read(br, 1) + 1;
        int is8 = (int)imgc_vp8l_read(br, 1);
        int s0 = (int)imgc_vp8l_read(br, is8 ? 8 : 1);
        if (br->err || s0 >= alphabet) {
            free(lens);
            return -1;
        }
        lens[s0] = 1;
        if (nsym == 2) {
            int s1 = (int)imgc_vp8l_read(br, 8);
            if (br->err || s1 >= alphabet || s1 == s0) {
                free(lens);
                return -1;
            }
            lens[s1] = 1;
        }
    } else {
        unsigned char cl_lens[19];
        imgc_vp8l_huff cl_h;
        int ncl = (int)imgc_vp8l_read(br, 4) + 4;
        int i, max_sym = alphabet, prev = 8;
        memset(cl_lens, 0, sizeof cl_lens);
        if (ncl > 19) {
            free(lens);
            return -1;
        }
        for (i = 0; i < ncl; i++) {
            cl_lens[cl_order[i]] = (unsigned char)imgc_vp8l_read(br, 3);
        }
        if (br->err || imgc_vp8l_huff_build(&cl_h, cl_lens, 19) != 0) {
            free(lens);
            return -1;
        }
        if (imgc_vp8l_read(br, 1)) {
            int lbits = 2 + 2 * (int)imgc_vp8l_read(br, 3);
            max_sym = 2 + (int)imgc_vp8l_read(br, lbits);
            if (max_sym > alphabet) {
                imgc_vp8l_huff_free(&cl_h);
                free(lens);
                return -1;
            }
        }
        for (i = 0; i < alphabet && max_sym > 0;) {
            int sym = imgc_vp8l_huff_dec(br, &cl_h);
            max_sym--;
            if (br->err || sym < 0) {
                imgc_vp8l_huff_free(&cl_h);
                free(lens);
                return -1;
            }
            if (sym < 16) {
                lens[i++] = (unsigned char)sym;
                if (sym != 0) {
                    prev = sym;
                }
            } else {
                int rep = 0, val = 0;
                if (sym == 16) {
                    rep = 3 + (int)imgc_vp8l_read(br, 2);
                    val = prev;
                } else if (sym == 17) {
                    rep = 3 + (int)imgc_vp8l_read(br, 3);
                } else {
                    rep = 11 + (int)imgc_vp8l_read(br, 7);
                }
                if (br->err || i + rep > alphabet) {
                    imgc_vp8l_huff_free(&cl_h);
                    free(lens);
                    return -1;
                }
                while (rep-- > 0) {
                    lens[i++] = (unsigned char)val;
                }
            }
        }
        imgc_vp8l_huff_free(&cl_h);
    }
    {
        int rc = imgc_vp8l_huff_build(h, lens, alphabet);
        free(lens);
        return rc;
    }
}

static int imgc_vp8l_prefix(imgc_vp8l_br *br, int code) {
    int extra, off;
    if (code < 4) {
        return code + 1;
    }
    extra = (code - 2) >> 1;
    off = (2 + (code & 1)) << extra;
    return off + (int)imgc_vp8l_read(br, extra) + 1;
}

typedef struct {
    imgc_vp8l_huff h[5];
} imgc_vp8l_group;

static int imgc_vp8l_decode_image(imgc_vp8l_br *br, int w, int h, int is_main, uint32_t **out_px) {
    static const int8_t dmap[120][2] = {
        {0, 1},  {1, 0},  {1, 1},  {-1, 1}, {0, 2},  {2, 0},  {1, 2},  {-1, 2}, {2, 1},  {-2, 1}, {2, 2},  {-2, 2},
        {0, 3},  {3, 0},  {1, 3},  {-1, 3}, {3, 1},  {-3, 1}, {2, 3},  {-2, 3}, {3, 2},  {-3, 2}, {0, 4},  {4, 0},
        {1, 4},  {-1, 4}, {4, 1},  {-4, 1}, {3, 3},  {-3, 3}, {2, 4},  {-2, 4}, {4, 2},  {-4, 2}, {0, 5},  {3, 4},
        {-3, 4}, {4, 3},  {-4, 3}, {5, 0},  {1, 5},  {-1, 5}, {5, 1},  {-5, 1}, {2, 5},  {-2, 5}, {5, 2},  {-5, 2},
        {4, 4},  {-4, 4}, {3, 5},  {-3, 5}, {5, 3},  {-5, 3}, {0, 6},  {6, 0},  {1, 6},  {-1, 6}, {6, 1},  {-6, 1},
        {2, 6},  {-2, 6}, {6, 2},  {-6, 2}, {4, 5},  {-4, 5}, {5, 4},  {-5, 4}, {3, 6},  {-3, 6}, {6, 3},  {-6, 3},
        {0, 7},  {7, 0},  {1, 7},  {-1, 7}, {5, 5},  {-5, 5}, {7, 1},  {-7, 1}, {4, 6},  {-4, 6}, {6, 4},  {-6, 4},
        {2, 7},  {-2, 7}, {7, 2},  {-7, 2}, {3, 7},  {-3, 7}, {7, 3},  {-7, 3}, {5, 6},  {-5, 6}, {6, 5},  {-6, 5},
        {8, 0},  {4, 7},  {-4, 7}, {7, 4},  {-7, 4}, {8, 1},  {8, 2},  {6, 6},  {-6, 6}, {8, 3},  {5, 7},  {-5, 7},
        {7, 5},  {-7, 5}, {8, 4},  {6, 7},  {-6, 7}, {7, 6},  {-7, 6}, {8, 5},  {7, 7},  {-7, 7}, {8, 6},  {8, 7}};
    int use_cache = (int)imgc_vp8l_read(br, 1), cache_bits = 0, cache_size = 0;
    uint32_t *cache = NULL, *meta = NULL, *px = NULL;
    int hbits = 0, meta_w = 0, ngroups = 1, i;
    imgc_vp8l_group *groups = NULL;
    size_t total, pos = 0;

    if (!imgc_valid_dims(w, h) || br->err) {
        return -1;
    }
    if (use_cache) {
        cache_bits = (int)imgc_vp8l_read(br, 4);
        if (br->err || cache_bits < 1 || cache_bits > 11) {
            return -1;
        }
        cache_size = 1 << cache_bits;
        cache = calloc((size_t)cache_size, sizeof(uint32_t));
        if (!cache) {
            return -1;
        }
    }
    if (is_main && imgc_vp8l_read(br, 1)) {
        int meta_h;
        size_t msz, k;
        hbits = (int)imgc_vp8l_read(br, 3) + 2;
        if (br->err) {
            goto fail;
        }
        meta_w = (w + (1 << hbits) - 1) >> hbits;
        meta_h = (h + (1 << hbits) - 1) >> hbits;
        if (imgc_vp8l_decode_image(br, meta_w, meta_h, 0, &meta) != 0) {
            goto fail;
        }
        msz = (size_t)meta_w * (size_t)meta_h;
        ngroups = 0;
        for (k = 0; k < msz; k++) {
            int g = (int)((meta[k] >> 8) & 0xffffU);
            if (g >= ngroups) {
                ngroups = g + 1;
            }
        }
        if (ngroups <= 0 || ngroups > 65536) {
            goto fail;
        }
    }
    groups = calloc((size_t)ngroups, sizeof *groups);
    if (!groups) {
        goto fail;
    }
    for (i = 0; i < ngroups; i++) {
        int sizes[5] = {256 + 24 + cache_size, 256, 256, 256, 40};
        int t;
        for (t = 0; t < 5; t++) {
            if (imgc_vp8l_read_huff(br, &groups[i].h[t], sizes[t]) != 0) {
                goto fail;
            }
        }
    }

    total = (size_t)w * (size_t)h;
    px = calloc(total, sizeof(uint32_t));
    if (!px) {
        goto fail;
    }
    while (pos < total) {
        int x = (int)(pos % (size_t)w), y = (int)(pos / (size_t)w);
        int g = meta ? (int)((meta[(size_t)(y >> hbits) * (size_t)meta_w + (size_t)(x >> hbits)] >> 8) & 0xffffU) : 0;
        const imgc_vp8l_group *gr = &groups[g];
        int sym = imgc_vp8l_huff_dec(br, &gr->h[0]);
        if (br->err || sym < 0) {
            goto fail;
        }
        if (sym < 256) {
            int r = imgc_vp8l_huff_dec(br, &gr->h[1]);
            int b = imgc_vp8l_huff_dec(br, &gr->h[2]);
            int a = imgc_vp8l_huff_dec(br, &gr->h[3]);
            uint32_t argb;
            if (br->err || r < 0 || b < 0 || a < 0) {
                goto fail;
            }
            argb = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)sym << 8) | (uint32_t)b;
            px[pos++] = argb;
            if (cache) {
                cache[(0x1e35a7bdU * argb) >> (32 - cache_bits)] = argb;
            }
        } else if (sym < 280) {
            int len = imgc_vp8l_prefix(br, sym - 256);
            int dsym = imgc_vp8l_huff_dec(br, &gr->h[4]);
            int dist_code, dist, k;
            if (br->err || dsym < 0 || dsym >= 40) {
                goto fail;
            }
            dist_code = imgc_vp8l_prefix(br, dsym);
            if (br->err || len <= 0) {
                goto fail;
            }
            if (dist_code <= 120) {
                int dx = dmap[dist_code - 1][0], dy = dmap[dist_code - 1][1];
                dist = dy * w + dx;
                if (dist < 1) {
                    dist = 1;
                }
            } else {
                dist = dist_code - 120;
            }
            if ((size_t)dist > pos || (size_t)len > total - pos) {
                goto fail;
            }
            for (k = 0; k < len; k++) {
                uint32_t argb = px[pos - (size_t)dist];
                px[pos++] = argb;
                if (cache) {
                    cache[(0x1e35a7bdU * argb) >> (32 - cache_bits)] = argb;
                }
            }
        } else {
            int cidx = sym - 280;
            uint32_t argb;
            if (!cache || cidx >= cache_size) {
                goto fail;
            }
            argb = cache[cidx];
            px[pos++] = argb;
        }
    }

    for (i = 0; i < ngroups; i++) {
        int t;
        for (t = 0; t < 5; t++) {
            imgc_vp8l_huff_free(&groups[i].h[t]);
        }
    }
    free(groups);
    free(meta);
    free(cache);
    *out_px = px;
    return 0;

fail:
    if (groups) {
        for (i = 0; i < ngroups; i++) {
            int t;
            for (t = 0; t < 5; t++) {
                imgc_vp8l_huff_free(&groups[i].h[t]);
            }
        }
        free(groups);
    }
    free(meta);
    free(cache);
    free(px);
    return -1;
}

static uint32_t imgc_argb_add(uint32_t a, uint32_t b) {
    uint32_t lo = (a & 0x00ff00ffU) + (b & 0x00ff00ffU);
    uint32_t hi = ((a >> 8) & 0x00ff00ffU) + ((b >> 8) & 0x00ff00ffU);
    return (lo & 0x00ff00ffU) | ((hi & 0x00ff00ffU) << 8);
}

static uint32_t imgc_argb_avg2(uint32_t a, uint32_t b) {
    return (a & b) + (((a ^ b) & 0xfefefefeU) >> 1);
}

static uint32_t imgc_vp8l_clamp_add_sub_full(uint32_t a, uint32_t b, uint32_t c) {
    uint32_t res = 0;
    int s;
    for (s = 0; s < 32; s += 8) {
        int v = (int)((a >> s) & 0xffU) + (int)((b >> s) & 0xffU) - (int)((c >> s) & 0xffU);
        res |= (uint32_t)imgc_clamp_u8(v) << s;
    }
    return res;
}

static uint32_t imgc_vp8l_clamp_add_sub_half(uint32_t a, uint32_t b) {
    uint32_t res = 0;
    int s;
    for (s = 0; s < 32; s += 8) {
        int va = (int)((a >> s) & 0xffU), vb = (int)((b >> s) & 0xffU);
        int v = va + (va - vb) / 2;
        res |= (uint32_t)imgc_clamp_u8(v) << s;
    }
    return res;
}

static uint32_t imgc_vp8l_select(uint32_t l, uint32_t t, uint32_t tl) {
    int pl = 0, pt = 0, s;
    for (s = 0; s < 32; s += 8) {
        int vl = (int)((l >> s) & 0xffU), vt = (int)((t >> s) & 0xffU), vtl = (int)((tl >> s) & 0xffU);
        int p = vl + vt - vtl;
        int dl = p - vl, dt = p - vt;
        pl += dl < 0 ? -dl : dl;
        pt += dt < 0 ? -dt : dt;
    }
    return pl < pt ? l : t;
}

static uint32_t imgc_vp8l_predict(int mode, uint32_t l, uint32_t t, uint32_t tl, uint32_t tr) {
    switch (mode) {
    case 0: return 0xff000000U;
    case 1: return l;
    case 2: return t;
    case 3: return tr;
    case 4: return tl;
    case 5: return imgc_argb_avg2(imgc_argb_avg2(l, tr), t);
    case 6: return imgc_argb_avg2(l, tl);
    case 7: return imgc_argb_avg2(l, t);
    case 8: return imgc_argb_avg2(tl, t);
    case 9: return imgc_argb_avg2(t, tr);
    case 10: return imgc_argb_avg2(imgc_argb_avg2(l, tl), imgc_argb_avg2(t, tr));
    case 11: return imgc_vp8l_select(l, t, tl);
    case 12: return imgc_vp8l_clamp_add_sub_full(l, t, tl);
    case 13: return imgc_vp8l_clamp_add_sub_half(imgc_argb_avg2(l, t), tl);
    default: return 0xff000000U;
    }
}

typedef struct {
    int type;
    int bits;
    int xsize, ysize;
    int orig_w;
    uint32_t *data;
} imgc_vp8l_xform;

static int imgc_decode_vp8l(const unsigned char *data, size_t len, pic_rgba *out) {
    imgc_vp8l_br br;
    imgc_vp8l_xform xf[4];
    int nxf = 0, seen = 0, w, h, cur_w, version, i;
    uint32_t *px = NULL;
    unsigned char *rgba = NULL;

    memset(xf, 0, sizeof xf);
    if (len < 5 || data[0] != 0x2f) {
        return -1;
    }
    memset(&br, 0, sizeof br);
    br.data = data + 1;
    br.len = len - 1;
    w = (int)imgc_vp8l_read(&br, 14) + 1;
    h = (int)imgc_vp8l_read(&br, 14) + 1;
    (void)imgc_vp8l_read(&br, 1); /* alpha_is_used */
    version = (int)imgc_vp8l_read(&br, 3);
    if (br.err || version != 0 || !imgc_valid_dims(w, h)) {
        return -1;
    }
    cur_w = w;

    while (imgc_vp8l_read(&br, 1)) {
        int type = (int)imgc_vp8l_read(&br, 2);
        if (br.err || nxf >= 4 || (seen & (1 << type))) {
            goto fail;
        }
        seen |= 1 << type;
        xf[nxf].type = type;
        xf[nxf].orig_w = cur_w;
        if (type == 0 || type == 1) {
            int bits = (int)imgc_vp8l_read(&br, 3) + 2;
            int tw = (cur_w + (1 << bits) - 1) >> bits;
            int th = (h + (1 << bits) - 1) >> bits;
            if (br.err || imgc_vp8l_decode_image(&br, tw, th, 0, &xf[nxf].data) != 0) {
                goto fail;
            }
            xf[nxf].bits = bits;
            xf[nxf].xsize = tw;
            xf[nxf].ysize = th;
        } else if (type == 3) {
            int psize = (int)imgc_vp8l_read(&br, 8) + 1;
            int xbits = psize <= 2 ? 3 : psize <= 4 ? 2 : psize <= 16 ? 1 : 0;
            int k;
            if (br.err || imgc_vp8l_decode_image(&br, psize, 1, 0, &xf[nxf].data) != 0) {
                goto fail;
            }
            for (k = 1; k < psize; k++) {
                xf[nxf].data[k] = imgc_argb_add(xf[nxf].data[k], xf[nxf].data[k - 1]);
            }
            xf[nxf].bits = xbits;
            xf[nxf].xsize = psize;
            cur_w = (cur_w + (1 << xbits) - 1) >> xbits;
        }
        nxf++;
    }

    if (imgc_vp8l_decode_image(&br, cur_w, h, 1, &px) != 0) {
        goto fail;
    }

    for (i = nxf - 1; i >= 0; i--) {
        int x, y;
        if (xf[i].type == 0) { /* inverse predictor */
            px[0] = imgc_argb_add(px[0], 0xff000000U);
            for (x = 1; x < cur_w; x++) {
                px[x] = imgc_argb_add(px[x], px[x - 1]);
            }
            for (y = 1; y < h; y++) {
                size_t row = (size_t)y * (size_t)cur_w;
                px[row] = imgc_argb_add(px[row], px[row - (size_t)cur_w]);
                for (x = 1; x < cur_w; x++) {
                    int mode = (int)((xf[i].data[(size_t)(y >> xf[i].bits) * (size_t)xf[i].xsize +
                                                 (size_t)(x >> xf[i].bits)] >>
                                      8) &
                                     0x0fU);
                    /* RFC 9649 §3.7.1: at the right edge (x + 1 == cur_w), TR is the leftmost pixel of row y (px[row]). */
                    uint32_t tr = (x + 1 < cur_w) ? px[row - (size_t)cur_w + (size_t)x + 1] : px[row];
                    uint32_t pred =
                        imgc_vp8l_predict(mode, px[row + (size_t)x - 1], px[row - (size_t)cur_w + (size_t)x],
                                          px[row - (size_t)cur_w + (size_t)x - 1], tr);
                    px[row + (size_t)x] = imgc_argb_add(px[row + (size_t)x], pred);
                }
            }
        } else if (xf[i].type == 1) { /* inverse color transform */
            for (y = 0; y < h; y++) {
                for (x = 0; x < cur_w; x++) {
                    uint32_t ct = xf[i].data[(size_t)(y >> xf[i].bits) * (size_t)xf[i].xsize +
                                             (size_t)(x >> xf[i].bits)];
                    int8_t g2r = (int8_t)(ct & 0xffU);
                    int8_t g2b = (int8_t)((ct >> 8) & 0xffU);
                    int8_t r2b = (int8_t)((ct >> 16) & 0xffU);
                    uint32_t p = px[(size_t)y * (size_t)cur_w + (size_t)x];
                    int8_t g = (int8_t)((p >> 8) & 0xffU);
                    int r = (int)((p >> 16) & 0xffU) + (((int)g2r * (int)g) >> 5);
                    int b = (int)(p & 0xffU) + (((int)g2b * (int)g) >> 5);
                    b += ((int)r2b * (int)(int8_t)(r & 0xff)) >> 5;
                    px[(size_t)y * (size_t)cur_w + (size_t)x] =
                        (p & 0xff00ff00U) | ((uint32_t)(r & 0xff) << 16) | (uint32_t)(b & 0xff);
                }
            }
        } else if (xf[i].type == 2) { /* inverse subtract-green */
            size_t tot = (size_t)cur_w * (size_t)h, k;
            for (k = 0; k < tot; k++) {
                uint32_t p = px[k];
                uint32_t g = (p >> 8) & 0xffU;
                uint32_t r = ((p >> 16) + g) & 0xffU;
                uint32_t b = (p + g) & 0xffU;
                px[k] = (p & 0xff00ff00U) | (r << 16) | b;
            }
        } else if (xf[i].type == 3) { /* inverse color indexing */
            int new_w = xf[i].orig_w;
            int xbits = xf[i].bits;
            int psize = xf[i].xsize;
            uint32_t *unpacked = calloc((size_t)new_w * (size_t)h, sizeof(uint32_t));
            if (!unpacked) {
                goto fail;
            }
            if (xbits == 0) {
                for (y = 0; y < h; y++) {
                    for (x = 0; x < new_w; x++) {
                        int idx = (int)((px[(size_t)y * (size_t)cur_w + (size_t)x] >> 8) & 0xffU);
                        unpacked[(size_t)y * (size_t)new_w + (size_t)x] = idx < psize ? xf[i].data[idx] : 0U;
                    }
                }
            } else {
                int ppb = 1 << xbits;
                int bpp = 8 >> xbits;
                unsigned mask = (1U << bpp) - 1U;
                for (y = 0; y < h; y++) {
                    for (x = 0; x < new_w; x++) {
                        uint32_t packed = (px[(size_t)y * (size_t)cur_w + (size_t)(x >> xbits)] >> 8) & 0xffU;
                        int idx = (int)((packed >> ((x & (ppb - 1)) * bpp)) & mask);
                        unpacked[(size_t)y * (size_t)new_w + (size_t)x] = idx < psize ? xf[i].data[idx] : 0U;
                    }
                }
            }
            free(px);
            px = unpacked;
            cur_w = new_w;
        }
    }

    if (cur_w != w) {
        goto fail;
    }
    rgba = imgc_alloc_rgba(w, h);
    if (!rgba) {
        goto fail;
    }
    {
        size_t tot = (size_t)w * (size_t)h, k;
        for (k = 0; k < tot; k++) {
            uint32_t p = px[k];
            rgba[k * 4] = (unsigned char)((p >> 16) & 0xffU);
            rgba[k * 4 + 1] = (unsigned char)((p >> 8) & 0xffU);
            rgba[k * 4 + 2] = (unsigned char)(p & 0xffU);
            rgba[k * 4 + 3] = (unsigned char)((p >> 24) & 0xffU);
        }
    }
    for (i = 0; i < nxf; i++) {
        free(xf[i].data);
    }
    free(px);
    out->px = rgba;
    out->w = w;
    out->h = h;
    return 0;

fail:
    for (i = 0; i < nxf; i++) {
        free(xf[i].data);
    }
    free(px);
    free(rgba);
    return -1;
}

static int imgc_decode_webp(const unsigned char *data, size_t len, pic_rgba *out) {
    size_t off = 12;
    uint32_t riff_sz;
    if (len < 20 || memcmp(data, "RIFF", 4) != 0 || memcmp(data + 8, "WEBP", 4) != 0) {
        return -1;
    }
    riff_sz = imgc_u32le(data, 4);
    if (riff_sz < 4 || (uint64_t)riff_sz > (uint64_t)(len - 8)) {
        return -1;
    }
    while (off + 8 <= len) {
        uint32_t csz = imgc_u32le(data, off + 4);
        size_t dstart = off + 8;
        if ((uint64_t)csz > (uint64_t)(len - dstart)) {
            return -1;
        }
        if (memcmp(data + off, "VP8L", 4) == 0) {
            int orient;
            if (imgc_decode_vp8l(data + dstart, (size_t)csz, out) != 0) {
                return -1;
            }
            orient = pic_image_exif_orientation(data, len);
            if (orient > 1 && imgc_apply_exif(out, orient) != 0) {
                pic_rgba_free(out);
                return -1;
            }
            return 0;
        }
        if (memcmp(data + off, "VP8 ", 4) == 0 || memcmp(data + off, "ANIM", 4) == 0) {
            return -1; /* lossy / animated WebP not decoded */
        }
        off = dstart + (size_t)csz + (csz & 1U);
    }
    return -1;
}

/* ---- top-level decode ----------------------------------------------------------------------- */

int pic_image_decode(const unsigned char *data, size_t len, pic_rgba *out) {
    static const unsigned char png_sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    if (!data || !out || len < 4) {
        return -1;
    }
    out->px = NULL;
    out->w = out->h = 0;
    if (len >= 8 && memcmp(data, png_sig, 8) == 0) {
        return imgc_decode_png(data, len, out);
    }
    if (data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff) {
        return imgc_decode_jpeg(data, len, out);
    }
    if (len >= 6 && (memcmp(data, "GIF87a", 6) == 0 || memcmp(data, "GIF89a", 6) == 0)) {
        return imgc_decode_gif(data, len, out);
    }
    if (len >= 26 && data[0] == 'B' && data[1] == 'M') {
        return imgc_decode_bmp(data, len, out);
    }
    if (len >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) {
        return imgc_decode_webp(data, len, out);
    }
    return -1;
}

/* ---- separable 2-pass premultiplied-alpha scaler -------------------------------------------- */

static double imgc_lanczos3(double x) {
    static const double pi = 3.14159265358979323846;
    double ax = x < 0.0 ? -x : x;
    if (ax < 1e-12) {
        return 1.0;
    }
    if (ax >= 3.0) {
        return 0.0;
    }
    {
        double pix = pi * ax;
        return (sin(pix) / pix) * (sin(pix / 3.0) / (pix / 3.0));
    }
}

typedef struct {
    int start, count;
    size_t woff;
} imgc_tap;

static int imgc_build_taps(int src_n, int dst_n, imgc_tap **taps_out, float **weights_out) {
    double scale = (double)dst_n / (double)src_n;
    int use_box = scale < 0.5;
    double radius = use_box ? (0.5 / scale) : (scale < 1.0 ? 3.0 / scale : 3.0);
    double fscale = use_box ? 1.0 : (scale < 1.0 ? scale : 1.0);
    imgc_tap *taps = calloc((size_t)dst_n, sizeof *taps);
    size_t total_w = 0;
    float *weights = NULL;
    int i;

    if (!taps) {
        return -1;
    }
    for (i = 0; i < dst_n; i++) {
        double center = ((double)i + 0.5) / scale - 0.5;
        int lo = (int)floor(center - radius);
        int hi = (int)ceil(center + radius);
        if (lo < 0) {
            lo = 0;
        }
        if (hi >= src_n) {
            hi = src_n - 1;
        }
        taps[i].start = lo;
        taps[i].count = hi - lo + 1;
        taps[i].woff = total_w;
        total_w += (size_t)taps[i].count;
    }
    weights = malloc((total_w ? total_w : 1) * sizeof(float));
    if (!weights) {
        free(taps);
        return -1;
    }
    for (i = 0; i < dst_n; i++) {
        double center = ((double)i + 0.5) / scale - 0.5;
        double sum = 0.0;
        int k;
        for (k = 0; k < taps[i].count; k++) {
            double d = ((double)(taps[i].start + k) - center);
            double w;
            if (use_box) {
                double half = 0.5 / scale;
                double lo = d - 0.5, hi = d + 0.5;
                if (lo < -half) {
                    lo = -half;
                }
                if (hi > half) {
                    hi = half;
                }
                w = hi > lo ? hi - lo : 0.0;
            } else {
                w = imgc_lanczos3(d * fscale);
            }
            weights[taps[i].woff + (size_t)k] = (float)w;
            sum += w;
        }
        if (sum > 1e-12) {
            float inv = (float)(1.0 / sum);
            for (k = 0; k < taps[i].count; k++) {
                weights[taps[i].woff + (size_t)k] *= inv;
            }
        } else if (taps[i].count > 0) {
            weights[taps[i].woff] = 1.0f;
        }
    }
    *taps_out = taps;
    *weights_out = weights;
    return 0;
}

int pic_image_scale(const pic_rgba *src, int dst_w, int dst_h, pic_rgba *out) {
    imgc_tap *xtaps = NULL, *ytaps = NULL;
    float *xw = NULL, *yw = NULL, *tmp = NULL;
    unsigned char *dst = NULL;
    uint64_t tmp_elems;
    int y, x;

    if (!src || !src->px || !out || !imgc_valid_dims(src->w, src->h) || !imgc_valid_dims(dst_w, dst_h)) {
        return -1;
    }
    out->px = NULL;
    out->w = out->h = 0;
    if (src->w == dst_w && src->h == dst_h) {
        dst = imgc_alloc_rgba(dst_w, dst_h);
        if (!dst) {
            return -1;
        }
        memcpy(dst, src->px, (size_t)dst_w * (size_t)dst_h * 4);
        out->px = dst;
        out->w = dst_w;
        out->h = dst_h;
        return 0;
    }

    tmp_elems = (uint64_t)dst_w * (uint64_t)src->h * 4ULL;
    if (tmp_elems > (uint64_t)(SIZE_MAX / sizeof(float))) {
        return -1;
    }
    tmp = malloc((size_t)tmp_elems * sizeof(float));
    dst = imgc_alloc_rgba(dst_w, dst_h);
    if (!tmp || !dst || imgc_build_taps(src->w, dst_w, &xtaps, &xw) != 0 ||
        imgc_build_taps(src->h, dst_h, &ytaps, &yw) != 0) {
        free(tmp);
        free(dst);
        free(xtaps);
        free(xw);
        free(ytaps);
        free(yw);
        return -1;
    }

    /* Pass 1: horizontal into premultiplied-alpha float buffer. */
    for (y = 0; y < src->h; y++) {
        const unsigned char *srow = src->px + (size_t)y * (size_t)src->w * 4;
        float *trow = tmp + (size_t)y * (size_t)dst_w * 4;
        for (x = 0; x < dst_w; x++) {
            const imgc_tap *tp = &xtaps[x];
            const float *w = xw + tp->woff;
            float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
            int k;
            for (k = 0; k < tp->count; k++) {
                const unsigned char *p = srow + (size_t)(tp->start + k) * 4;
                float wk = w[k];
                float pa = (float)p[3] * (1.0f / 255.0f);
                float wa = wk * pa;
                r += (float)p[0] * wa;
                g += (float)p[1] * wa;
                b += (float)p[2] * wa;
                a += wa;
            }
            trow[(size_t)x * 4] = r;
            trow[(size_t)x * 4 + 1] = g;
            trow[(size_t)x * 4 + 2] = b;
            trow[(size_t)x * 4 + 3] = a;
        }
    }

    /* Pass 2: vertical + un-premultiply. */
    for (y = 0; y < dst_h; y++) {
        const imgc_tap *tp = &ytaps[y];
        const float *w = yw + tp->woff;
        unsigned char *drow = dst + (size_t)y * (size_t)dst_w * 4;
        for (x = 0; x < dst_w; x++) {
            float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
            int k;
            for (k = 0; k < tp->count; k++) {
                const float *p = tmp + ((size_t)(tp->start + k) * (size_t)dst_w + (size_t)x) * 4;
                float wk = w[k];
                r += p[0] * wk;
                g += p[1] * wk;
                b += p[2] * wk;
                a += p[3] * wk;
            }
            if (a > 1e-6f) {
                float inv_a = 1.0f / a;
                drow[(size_t)x * 4] = imgc_clamp_u8((int)floorf(r * inv_a + 0.5f));
                drow[(size_t)x * 4 + 1] = imgc_clamp_u8((int)floorf(g * inv_a + 0.5f));
                drow[(size_t)x * 4 + 2] = imgc_clamp_u8((int)floorf(b * inv_a + 0.5f));
                drow[(size_t)x * 4 + 3] = imgc_clamp_u8((int)floorf(a * 255.0f + 0.5f));
            } else {
                drow[(size_t)x * 4] = drow[(size_t)x * 4 + 1] = drow[(size_t)x * 4 + 2] = drow[(size_t)x * 4 + 3] = 0;
            }
        }
    }

    free(tmp);
    free(xtaps);
    free(xw);
    free(ytaps);
    free(yw);
    out->px = dst;
    out->w = dst_w;
    out->h = dst_h;
    return 0;
}

/* ---- PNG encoder ---------------------------------------------------------------------------- */

static void imgc_png_chunk(imgc_buf *out, const char type[4], const unsigned char *payload, size_t len) {
    uLong c = crc32(0L, Z_NULL, 0);
    c = crc32(c, (const Bytef *)type, 4);
    if (len > 0) {
        c = crc32(c, payload, (uInt)len);
    }
    imgc_buf_be32(out, (uint32_t)len);
    imgc_buf_write(out, type, 4);
    imgc_buf_write(out, payload, len);
    imgc_buf_be32(out, (uint32_t)c);
}

int pic_image_encode_png(const pic_rgba *img, unsigned char **out, size_t *out_len) {
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    int opaque = 1, bpp, y, x;
    size_t i, total, rowbytes, raw_len;
    unsigned char *raw = NULL, *cur_rgb = NULL, *prev_rgb = NULL, *cand = NULL;
    unsigned char ihdr[13];
    imgc_buf zbuf = {NULL, 0, 0, 0}, png = {NULL, 0, 0, 0};
    z_stream zs;
    int zinit = 0;

    if (!img || !img->px || !out || !out_len || !imgc_valid_dims(img->w, img->h)) {
        return -1;
    }
    *out = NULL;
    *out_len = 0;
    total = (size_t)img->w * (size_t)img->h;
    for (i = 0; i < total; i++) {
        if (img->px[i * 4 + 3] != 255) {
            opaque = 0;
            break;
        }
    }
    bpp = opaque ? 3 : 4;
    rowbytes = (size_t)img->w * (size_t)bpp;
    raw_len = (size_t)img->h * (1 + rowbytes);
    raw = malloc(raw_len);
    cur_rgb = malloc(rowbytes);
    prev_rgb = calloc(rowbytes, 1);
    cand = malloc(rowbytes);
    if (!raw || !cur_rgb || !prev_rgb || !cand) {
        goto fail;
    }

    /* Adaptive row filtering: pick lowest MAD among None, Sub, Up, Paeth. */
    for (y = 0; y < img->h; y++) {
        const unsigned char *s = img->px + (size_t)y * (size_t)img->w * 4;
        unsigned char *dst = raw + (size_t)y * (1 + rowbytes);
        int best_f = 0;
        size_t best_score = SIZE_MAX;
        static const int filts[4] = {0, 1, 2, 4};
        int fi;

        if (opaque) {
            for (x = 0; x < img->w; x++) {
                cur_rgb[(size_t)x * 3] = s[(size_t)x * 4];
                cur_rgb[(size_t)x * 3 + 1] = s[(size_t)x * 4 + 1];
                cur_rgb[(size_t)x * 3 + 2] = s[(size_t)x * 4 + 2];
            }
        } else {
            memcpy(cur_rgb, s, rowbytes);
        }

        for (fi = 0; fi < 4; fi++) {
            int f = filts[fi];
            size_t score = 0, j;
            for (j = 0; j < rowbytes; j++) {
                unsigned char v = cur_rgb[j];
                unsigned char a = j >= (size_t)bpp ? cur_rgb[j - (size_t)bpp] : 0;
                unsigned char b = prev_rgb[j];
                unsigned char c = j >= (size_t)bpp ? prev_rgb[j - (size_t)bpp] : 0;
                unsigned char d = f == 0 ? v
                                  : f == 1 ? (unsigned char)(v - a)
                                  : f == 2 ? (unsigned char)(v - b)
                                           : (unsigned char)(v - imgc_paeth(a, b, c));
                cand[j] = d;
                score += (size_t)(d < 128 ? d : 256 - d);
            }
            if (score < best_score) {
                best_score = score;
                best_f = f;
                dst[0] = (unsigned char)best_f;
                memcpy(dst + 1, cand, rowbytes);
            }
        }
        memcpy(prev_rgb, cur_rgb, rowbytes);
    }
    free(cur_rgb);
    free(prev_rgb);
    free(cand);
    cur_rgb = prev_rgb = cand = NULL;

    memset(&zs, 0, sizeof zs);
    if (deflateInit(&zs, Z_DEFAULT_COMPRESSION) != Z_OK) {
        goto fail;
    }
    zinit = 1;
    {
        size_t in_pos = 0;
        int rc;
        do {
            size_t rem = raw_len - in_pos;
            uInt chunk = rem > (size_t)UINT_MAX ? UINT_MAX : (uInt)rem;
            int flush = (in_pos + chunk == raw_len) ? Z_FINISH : Z_NO_FLUSH;
            zs.next_in = raw + in_pos;
            zs.avail_in = chunk;
            do {
                if (imgc_buf_reserve(&zbuf, 16384) != 0) {
                    goto fail;
                }
                zs.next_out = zbuf.d + zbuf.len;
                zs.avail_out = (uInt)(zbuf.cap - zbuf.len > 65536 ? 65536 : zbuf.cap - zbuf.len);
                rc = deflate(&zs, flush);
                if (rc != Z_OK && rc != Z_STREAM_END) {
                    goto fail;
                }
                zbuf.len = (size_t)(zs.next_out - zbuf.d);
            } while (zs.avail_out == 0);
            in_pos += chunk;
        } while (in_pos < raw_len || rc != Z_STREAM_END);
    }
    deflateEnd(&zs);
    zinit = 0;
    free(raw);
    raw = NULL;

    imgc_buf_write(&png, sig, 8);
    ihdr[0] = (unsigned char)(img->w >> 24);
    ihdr[1] = (unsigned char)(img->w >> 16);
    ihdr[2] = (unsigned char)(img->w >> 8);
    ihdr[3] = (unsigned char)img->w;
    ihdr[4] = (unsigned char)(img->h >> 24);
    ihdr[5] = (unsigned char)(img->h >> 16);
    ihdr[6] = (unsigned char)(img->h >> 8);
    ihdr[7] = (unsigned char)img->h;
    ihdr[8] = 8;
    ihdr[9] = (unsigned char)(opaque ? 2 : 6);
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = 0;
    imgc_png_chunk(&png, "IHDR", ihdr, 13);
    {
        size_t off = 0;
        while (off < zbuf.len) {
            size_t part = zbuf.len - off;
            if (part > 65536) {
                part = 65536;
            }
            imgc_png_chunk(&png, "IDAT", zbuf.d + off, part);
            off += part;
        }
    }
    imgc_png_chunk(&png, "IEND", NULL, 0);
    free(zbuf.d);
    if (png.err) {
        free(png.d);
        return -1;
    }
    *out = png.d;
    *out_len = png.len;
    return 0;

fail:
    if (zinit) {
        deflateEnd(&zs);
    }
    free(raw);
    free(cur_rgb);
    free(prev_rgb);
    free(cand);
    free(zbuf.d);
    free(png.d);
    return -1;
}

/* ---- JPEG baseline YCbCr 4:2:0 encoder ------------------------------------------------------ */

static const unsigned char imgc_std_luma_q[64] = {
    16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,  14, 13, 16, 24, 40,  57,
    69, 56, 14, 17, 22,  29,  51,  87,  80, 62, 18, 22, 37,  56,  68,  109, 103, 77, 24, 35, 55,  64,
    81, 104, 113, 92, 49, 64,  78,  87,  103, 121, 120, 101, 72, 92,  95,  98,  112, 100, 103, 99};

static const unsigned char imgc_std_chroma_q[64] = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
    99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};

static const unsigned char imgc_dc_luma_bits[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
static const unsigned char imgc_dc_luma_vals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const unsigned char imgc_dc_chroma_bits[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
static const unsigned char imgc_dc_chroma_vals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};

static const unsigned char imgc_ac_luma_bits[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 125};
static const unsigned char imgc_ac_luma_vals[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71,
    0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
    0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37,
    0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
    0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
    0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3,
    0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};

static const unsigned char imgc_ac_chroma_bits[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 119};
static const unsigned char imgc_ac_chroma_vals[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22,
    0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1,
    0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36,
    0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
    0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
    0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a,
    0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
    0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};

typedef struct {
    uint16_t code[256];
    unsigned char len[256];
} imgc_jenc_huff;

static void imgc_jenc_build_huff(imgc_jenc_huff *h, const unsigned char bits[16], const unsigned char *vals) {
    uint16_t code = 0;
    int k = 0, b, i;
    memset(h, 0, sizeof *h);
    for (b = 1; b <= 16; b++) {
        for (i = 0; i < bits[b - 1]; i++) {
            unsigned char sym = vals[k++];
            h->code[sym] = code++;
            h->len[sym] = (unsigned char)b;
        }
        code = (uint16_t)(code << 1);
    }
}

typedef struct {
    imgc_buf *out;
    uint32_t bitbuf;
    int bitcnt;
} imgc_jenc_bw;

static void imgc_jenc_put_bits(imgc_jenc_bw *bw, unsigned val, int n) {
    bw->bitbuf = (bw->bitbuf << n) | (val & ((1U << n) - 1U));
    bw->bitcnt += n;
    while (bw->bitcnt >= 8) {
        unsigned char byte = (unsigned char)(bw->bitbuf >> (bw->bitcnt - 8));
        bw->bitcnt -= 8;
        imgc_buf_put(bw->out, byte);
        if (byte == 0xff) {
            imgc_buf_put(bw->out, 0x00);
        }
    }
}

static void imgc_jenc_flush(imgc_jenc_bw *bw) {
    if (bw->bitcnt > 0) {
        int pad = 8 - bw->bitcnt;
        imgc_jenc_put_bits(bw, (1U << pad) - 1U, pad);
    }
}

static int imgc_jenc_cat(int v) {
    int a = v < 0 ? -v : v, n = 0;
    while (a > 0) {
        a >>= 1;
        n++;
    }
    return n;
}

static void imgc_jenc_block(imgc_jenc_bw *bw, const double in[64], const unsigned char qt[64], const imgc_jenc_huff *dc_h,
                            const imgc_jenc_huff *ac_h, int *dc_pred) {
    double tmp[64];
    int qblk[64], i, j, k, diff, cat, last_nz = 0;

    for (i = 0; i < 8; i++) {
        for (j = 0; j < 8; j++) {
            double s = 0.0;
            for (k = 0; k < 8; k++) {
                s += in[i * 8 + k] * imgc_dct_c[j][k];
            }
            tmp[i * 8 + j] = s;
        }
    }
    for (j = 0; j < 8; j++) {
        for (i = 0; i < 8; i++) {
            double s = 0.0, q;
            int qv;
            for (k = 0; k < 8; k++) {
                s += imgc_dct_c[i][k] * tmp[k * 8 + j];
            }
            q = s / (double)qt[i * 8 + j];
            qv = (int)(q >= 0.0 ? floor(q + 0.5) : ceil(q - 0.5));
            if (qv < -1023) {
                qv = -1023;
            } else if (qv > 1023) {
                qv = 1023;
            }
            qblk[i * 8 + j] = qv;
        }
    }

    diff = qblk[0] - *dc_pred;
    *dc_pred = qblk[0];
    cat = imgc_jenc_cat(diff);
    imgc_jenc_put_bits(bw, dc_h->code[cat], dc_h->len[cat]);
    if (cat > 0) {
        unsigned bits = diff < 0 ? (unsigned)(diff + ((1 << cat) - 1)) : (unsigned)diff;
        imgc_jenc_put_bits(bw, bits, cat);
    }

    for (k = 63; k >= 1; k--) {
        if (qblk[imgc_zigzag[k]] != 0) {
            last_nz = k;
            break;
        }
    }
    for (k = 1; k <= last_nz;) {
        int zeros = 0, v;
        while (k <= last_nz && qblk[imgc_zigzag[k]] == 0) {
            zeros++;
            k++;
        }
        while (zeros >= 16) {
            imgc_jenc_put_bits(bw, ac_h->code[0xf0], ac_h->len[0xf0]);
            zeros -= 16;
        }
        v = qblk[imgc_zigzag[k++]];
        cat = imgc_jenc_cat(v);
        {
            unsigned char sym = (unsigned char)((zeros << 4) | cat);
            unsigned bits = v < 0 ? (unsigned)(v + ((1 << cat) - 1)) : (unsigned)v;
            imgc_jenc_put_bits(bw, ac_h->code[sym], ac_h->len[sym]);
            imgc_jenc_put_bits(bw, bits, cat);
        }
    }
    if (last_nz < 63) {
        imgc_jenc_put_bits(bw, ac_h->code[0x00], ac_h->len[0x00]);
    }
}

static void imgc_jenc_write_dht(imgc_buf *out, unsigned char info, const unsigned char bits[16],
                                const unsigned char *vals, int nvals) {
    imgc_buf_put(out, 0xff);
    imgc_buf_put(out, 0xc4);
    imgc_buf_be16(out, (uint16_t)(2 + 1 + 16 + nvals));
    imgc_buf_put(out, info);
    imgc_buf_write(out, bits, 16);
    imgc_buf_write(out, vals, (size_t)nvals);
}

int pic_image_encode_jpeg(const pic_rgba *img, int quality, unsigned char **out, size_t *out_len) {
    unsigned char lq[64], cq[64], qz[64];
    imgc_jenc_huff dc_y, ac_y, dc_c, ac_c;
    imgc_buf jpg = {NULL, 0, 0, 0};
    imgc_jenc_bw bw;
    int scale, i, my, mx, dc_pred[3] = {0, 0, 0};
    static const unsigned char jfif[18] = {0xff, 0xe0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00,
                                           0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00};

    if (!img || !img->px || !out || !out_len || !imgc_valid_dims(img->w, img->h)) {
        return -1;
    }
    *out = NULL;
    *out_len = 0;

    if (quality < 1) {
        quality = 1;
    } else if (quality > 100) {
        quality = 100;
    }
    scale = quality < 50 ? (5000 / quality) : (200 - 2 * quality);
    for (i = 0; i < 64; i++) {
        int lv = (imgc_std_luma_q[i] * scale + 50) / 100;
        int cv = (imgc_std_chroma_q[i] * scale + 50) / 100;
        lq[i] = (unsigned char)(lv < 1 ? 1 : lv > 255 ? 255 : lv);
        cq[i] = (unsigned char)(cv < 1 ? 1 : cv > 255 ? 255 : cv);
    }
    imgc_jenc_build_huff(&dc_y, imgc_dc_luma_bits, imgc_dc_luma_vals);
    imgc_jenc_build_huff(&ac_y, imgc_ac_luma_bits, imgc_ac_luma_vals);
    imgc_jenc_build_huff(&dc_c, imgc_dc_chroma_bits, imgc_dc_chroma_vals);
    imgc_jenc_build_huff(&ac_c, imgc_ac_chroma_bits, imgc_ac_chroma_vals);

    /* SOI + APP0 */
    imgc_buf_put(&jpg, 0xff);
    imgc_buf_put(&jpg, 0xd8);
    imgc_buf_write(&jpg, jfif, sizeof jfif);

    /* DQT 0 (luma) & 1 (chroma) */
    for (i = 0; i < 64; i++) {
        qz[i] = lq[imgc_zigzag[i]];
    }
    imgc_buf_put(&jpg, 0xff);
    imgc_buf_put(&jpg, 0xdb);
    imgc_buf_be16(&jpg, 67);
    imgc_buf_put(&jpg, 0);
    imgc_buf_write(&jpg, qz, 64);

    for (i = 0; i < 64; i++) {
        qz[i] = cq[imgc_zigzag[i]];
    }
    imgc_buf_put(&jpg, 0xff);
    imgc_buf_put(&jpg, 0xdb);
    imgc_buf_be16(&jpg, 67);
    imgc_buf_put(&jpg, 1);
    imgc_buf_write(&jpg, qz, 64);

    /* SOF0: 8-bit, 3 components Y(2x2), Cb(1x1), Cr(1x1) */
    imgc_buf_put(&jpg, 0xff);
    imgc_buf_put(&jpg, 0xc0);
    imgc_buf_be16(&jpg, 17);
    imgc_buf_put(&jpg, 8);
    imgc_buf_be16(&jpg, (uint16_t)img->h);
    imgc_buf_be16(&jpg, (uint16_t)img->w);
    imgc_buf_put(&jpg, 3);
    imgc_buf_put(&jpg, 1);
    imgc_buf_put(&jpg, 0x22);
    imgc_buf_put(&jpg, 0);
    imgc_buf_put(&jpg, 2);
    imgc_buf_put(&jpg, 0x11);
    imgc_buf_put(&jpg, 1);
    imgc_buf_put(&jpg, 3);
    imgc_buf_put(&jpg, 0x11);
    imgc_buf_put(&jpg, 1);

    /* DHT */
    imgc_jenc_write_dht(&jpg, 0x00, imgc_dc_luma_bits, imgc_dc_luma_vals, 12);
    imgc_jenc_write_dht(&jpg, 0x10, imgc_ac_luma_bits, imgc_ac_luma_vals, 162);
    imgc_jenc_write_dht(&jpg, 0x01, imgc_dc_chroma_bits, imgc_dc_chroma_vals, 12);
    imgc_jenc_write_dht(&jpg, 0x11, imgc_ac_chroma_bits, imgc_ac_chroma_vals, 162);

    /* SOS */
    imgc_buf_put(&jpg, 0xff);
    imgc_buf_put(&jpg, 0xda);
    imgc_buf_be16(&jpg, 12);
    imgc_buf_put(&jpg, 3);
    imgc_buf_put(&jpg, 1);
    imgc_buf_put(&jpg, 0x00);
    imgc_buf_put(&jpg, 2);
    imgc_buf_put(&jpg, 0x11);
    imgc_buf_put(&jpg, 3);
    imgc_buf_put(&jpg, 0x11);
    imgc_buf_put(&jpg, 0);
    imgc_buf_put(&jpg, 63);
    imgc_buf_put(&jpg, 0);

    bw.out = &jpg;
    bw.bitbuf = 0;
    bw.bitcnt = 0;

    for (my = 0; my < img->h; my += 16) {
        for (mx = 0; mx < img->w; mx += 16) {
            double y_blk[4][64], cb_blk[64], cr_blk[64];
            int dy, dx;
            memset(cb_blk, 0, sizeof cb_blk);
            memset(cr_blk, 0, sizeof cr_blk);
            for (dy = 0; dy < 16; dy++) {
                int sy = my + dy < img->h ? my + dy : img->h - 1;
                const unsigned char *srow = img->px + (size_t)sy * (size_t)img->w * 4;
                for (dx = 0; dx < 16; dx++) {
                    int sx = mx + dx < img->w ? mx + dx : img->w - 1;
                    const unsigned char *p = srow + (size_t)sx * 4;
                    int a = p[3];
                    double r = a == 255 ? (double)p[0] : (double)(p[0] * a + 255 * (255 - a) + 127) / 255.0;
                    double g = a == 255 ? (double)p[1] : (double)(p[1] * a + 255 * (255 - a) + 127) / 255.0;
                    double b = a == 255 ? (double)p[2] : (double)(p[2] * a + 255 * (255 - a) + 127) / 255.0;
                    double yv = 0.299 * r + 0.587 * g + 0.114 * b - 128.0;
                    double cbv = -0.168736 * r - 0.331264 * g + 0.5 * b;
                    double crv = 0.5 * r - 0.418688 * g - 0.081312 * b;
                    int bi = (dy >= 8 ? 2 : 0) + (dx >= 8 ? 1 : 0);
                    y_blk[bi][(dy & 7) * 8 + (dx & 7)] = yv;
                    cb_blk[(dy >> 1) * 8 + (dx >> 1)] += cbv * 0.25;
                    cr_blk[(dy >> 1) * 8 + (dx >> 1)] += crv * 0.25;
                }
            }
            for (i = 0; i < 4; i++) {
                imgc_jenc_block(&bw, y_blk[i], lq, &dc_y, &ac_y, &dc_pred[0]);
            }
            imgc_jenc_block(&bw, cb_blk, cq, &dc_c, &ac_c, &dc_pred[1]);
            imgc_jenc_block(&bw, cr_blk, cq, &dc_c, &ac_c, &dc_pred[2]);
            if (jpg.err) {
                free(jpg.d);
                return -1;
            }
        }
    }
    imgc_jenc_flush(&bw);
    imgc_buf_put(&jpg, 0xff);
    imgc_buf_put(&jpg, 0xd9);
    if (jpg.err) {
        free(jpg.d);
        return -1;
    }
    *out = jpg.d;
    *out_len = jpg.len;
    return 0;
}

/* ---- image.h codec seam adapters ------------------------------------------------------------ */

static int imgc_seam_decode(const unsigned char *data, size_t len, unsigned char **px, int *w, int *h) {
    pic_rgba r;
    if (pic_image_decode(data, len, &r) != 0) {
        return -1;
    }
    *px = r.px;
    *w = r.w;
    *h = r.h;
    return 0;
}

static int imgc_seam_scale(const unsigned char *src_px, int src_w, int src_h, int dst_w, int dst_h,
                           unsigned char **dst_px) {
    pic_rgba s, d;
    s.px = (unsigned char *)(uintptr_t)src_px;
    s.w = src_w;
    s.h = src_h;
    if (pic_image_scale(&s, dst_w, dst_h, &d) != 0) {
        return -1;
    }
    *dst_px = d.px;
    return 0;
}

static int imgc_seam_encode_png(const unsigned char *px, int w, int h, unsigned char **out, size_t *out_len) {
    pic_rgba s;
    s.px = (unsigned char *)(uintptr_t)px;
    s.w = w;
    s.h = h;
    return pic_image_encode_png(&s, out, out_len);
}

static int imgc_seam_encode_jpeg(const unsigned char *px, int w, int h, int quality, unsigned char **out,
                                 size_t *out_len) {
    pic_rgba s;
    s.px = (unsigned char *)(uintptr_t)px;
    s.w = w;
    s.h = h;
    return pic_image_encode_jpeg(&s, quality, out, out_len);
}

const pic_image_codec_ops pic_image_codec = {
    imgc_seam_decode,
    pic_image_exif_orientation,
    imgc_seam_scale,
    imgc_seam_encode_png,
    imgc_seam_encode_jpeg,
};
