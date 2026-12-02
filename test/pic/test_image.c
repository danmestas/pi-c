/* Unit tests for image_codec.c and image.c: PNG, JPEG (baseline, progressive,
 * subsampling, DRI/RST, EXIF 1..8), GIF, BMP, WebP lossless (VP8L),
 * premultiplied-alpha scaling, PNG/JPEG encoding, pic_image_process (autoResize,
 * BMP conversion, dimension hints, blockImages), and hostile/corrupt/zip-bomb
 * inputs under ASan/UBSan. */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "image.h"
#include "image_codec.h"
#include "zlib.h"

/* ---- minimal test builders ------------------------------------------------------------------ */

typedef struct {
    unsigned char *d;
    size_t len, cap;
} tbuf;

static void tb_put(tbuf *b, unsigned char v) {
    if (b->len == b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 256;
        b->d = realloc(b->d, nc);
        assert(b->d);
        b->cap = nc;
    }
    b->d[b->len++] = v;
}

static void tb_write(tbuf *b, const void *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        tb_put(b, ((const unsigned char *)p)[i]);
    }
}

static void tb_be16(tbuf *b, uint16_t v) {
    tb_put(b, (unsigned char)(v >> 8));
    tb_put(b, (unsigned char)v);
}

static void tb_be32(tbuf *b, uint32_t v) {
    tb_put(b, (unsigned char)(v >> 24));
    tb_put(b, (unsigned char)(v >> 16));
    tb_put(b, (unsigned char)(v >> 8));
    tb_put(b, (unsigned char)v);
}

static void tb_le16(tbuf *b, uint16_t v) {
    tb_put(b, (unsigned char)v);
    tb_put(b, (unsigned char)(v >> 8));
}

static void tb_le32(tbuf *b, uint32_t v) {
    tb_put(b, (unsigned char)v);
    tb_put(b, (unsigned char)(v >> 8));
    tb_put(b, (unsigned char)(v >> 16));
    tb_put(b, (unsigned char)(v >> 24));
}

static void tb_png_chunk(tbuf *b, const char type[4], const unsigned char *payload, size_t len) {
    uLong c = crc32(0L, Z_NULL, 0);
    c = crc32(c, (const Bytef *)type, 4);
    if (len) {
        c = crc32(c, payload, (uInt)len);
    }
    tb_be32(b, (uint32_t)len);
    tb_write(b, type, 4);
    tb_write(b, payload, len);
    tb_be32(b, (uint32_t)c);
}

static unsigned char *zlib_pack(const unsigned char *in, size_t in_len, size_t *out_len) {
    uLongf cap = compressBound((uLong)in_len);
    unsigned char *out = malloc(cap);
    assert(out);
    assert(compress2(out, &cap, in, (uLong)in_len, Z_DEFAULT_COMPRESSION) == Z_OK);
    *out_len = (size_t)cap;
    return out;
}

static unsigned char *make_png(int w, int h, int depth, int color, int interlace, const unsigned char *plte,
                               size_t plte_len, const unsigned char *trns, size_t trns_len, const unsigned char *raw,
                               size_t raw_len, size_t *out_len) {
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    unsigned char ihdr[13];
    size_t zlen = 0;
    unsigned char *z = zlib_pack(raw, raw_len, &zlen);
    tbuf b = {NULL, 0, 0};
    tb_write(&b, sig, 8);
    ihdr[0] = (unsigned char)(w >> 24);
    ihdr[1] = (unsigned char)(w >> 16);
    ihdr[2] = (unsigned char)(w >> 8);
    ihdr[3] = (unsigned char)w;
    ihdr[4] = (unsigned char)(h >> 24);
    ihdr[5] = (unsigned char)(h >> 16);
    ihdr[6] = (unsigned char)(h >> 8);
    ihdr[7] = (unsigned char)h;
    ihdr[8] = (unsigned char)depth;
    ihdr[9] = (unsigned char)color;
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = (unsigned char)interlace;
    tb_png_chunk(&b, "IHDR", ihdr, 13);
    if (plte) {
        tb_png_chunk(&b, "PLTE", plte, plte_len);
    }
    if (trns) {
        tb_png_chunk(&b, "tRNS", trns, trns_len);
    }
    tb_png_chunk(&b, "IDAT", z, zlen);
    tb_png_chunk(&b, "IEND", NULL, 0);
    free(z);
    *out_len = b.len;
    return b.d;
}

/* ---- PNG tests ------------------------------------------------------------------------------ */

static void test_png(void) {
    /* 1. 1-bit grayscale with tRNS (0 transparent, 1 white). */
    {
        unsigned char raw[] = {0, 0xa0, 0, 0x50}; /* 4x2: 1010, 0101 */
        unsigned char trns[] = {0, 0};
        size_t len = 0;
        unsigned char *png = make_png(4, 2, 1, 0, 0, NULL, 0, trns, 2, raw, sizeof raw, &len);
        pic_rgba img;
        assert(pic_image_decode(png, len, &img) == 0 && img.w == 4 && img.h == 2);
        assert(img.px[0] == 255 && img.px[3] == 255);
        assert(img.px[4] == 0 && img.px[7] == 0);
        assert(img.px[16] == 0 && img.px[19] == 0);
        assert(img.px[20] == 255 && img.px[23] == 255);
        pic_rgba_free(&img);
        free(png);
    }
    /* 2. 4-bit indexed PLTE + tRNS. */
    {
        unsigned char plte[] = {255, 0, 0, 0, 255, 0, 0, 0, 255};
        unsigned char trns[] = {128, 255, 0};
        unsigned char raw[] = {0, 0x01, 0, 0x20}; /* (0,1), (2,0) */
        size_t len = 0;
        unsigned char *png = make_png(2, 2, 4, 3, 0, plte, sizeof plte, trns, sizeof trns, raw, sizeof raw, &len);
        pic_rgba img;
        assert(pic_image_decode(png, len, &img) == 0 && img.w == 2 && img.h == 2);
        assert(img.px[0] == 255 && img.px[1] == 0 && img.px[2] == 0 && img.px[3] == 128);
        assert(img.px[4] == 0 && img.px[5] == 255 && img.px[6] == 0 && img.px[7] == 255);
        assert(img.px[8] == 0 && img.px[9] == 0 && img.px[10] == 255 && img.px[11] == 0);
        pic_rgba_free(&img);
        free(png);
    }
    /* 3. 16-bit RGBA and 16-bit gray+alpha. */
    {
        unsigned char raw[] = {0, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0};
        size_t len = 0;
        unsigned char *png = make_png(1, 1, 16, 6, 0, NULL, 0, NULL, 0, raw, sizeof raw, &len);
        pic_rgba img;
        assert(pic_image_decode(png, len, &img) == 0 && img.w == 1 && img.h == 1);
        assert(img.px[0] == 0x12 && img.px[1] == 0x56 && img.px[2] == 0x9a && img.px[3] == 0xde);
        pic_rgba_free(&img);
        free(png);
    }
    {
        unsigned char raw[] = {0, 0xab, 0x00, 0x40, 0xff};
        size_t len = 0;
        unsigned char *png = make_png(1, 1, 16, 4, 0, NULL, 0, NULL, 0, raw, sizeof raw, &len);
        pic_rgba img;
        assert(pic_image_decode(png, len, &img) == 0);
        assert(img.px[0] == 0xab && img.px[1] == 0xab && img.px[2] == 0xab && img.px[3] == 0x40);
        pic_rgba_free(&img);
        free(png);
    }
    /* 4. All 5 scanline filters (None, Sub, Up, Average, Paeth) on a 4x5 RGB image + tRNS. */
    {
        unsigned char orig[5][4 * 3];
        unsigned char filt[5][1 + 4 * 3];
        for (int y = 0; y < 5; y++) {
            for (int i = 0; i < 12; i++) {
                orig[y][i] = (unsigned char)((y * 37 + i * 19 + 5) & 0xff);
            }
            filt[y][0] = (unsigned char)y;
            for (int i = 0; i < 12; i++) {
                unsigned char v = orig[y][i];
                unsigned char a = i >= 3 ? orig[y][i - 3] : 0;
                unsigned char b = y > 0 ? orig[y - 1][i] : 0;
                unsigned char c = (y > 0 && i >= 3) ? orig[y - 1][i - 3] : 0;
                unsigned char pred = 0;
                if (y == 1) {
                    pred = a;
                } else if (y == 2) {
                    pred = b;
                } else if (y == 3) {
                    pred = (unsigned char)(((unsigned)a + (unsigned)b) >> 1);
                } else if (y == 4) {
                    int p = (int)a + (int)b - (int)c;
                    int pa = abs(p - (int)a), pb = abs(p - (int)b), pc = abs(p - (int)c);
                    pred = (pa <= pb && pa <= pc) ? a : pb <= pc ? b : c;
                }
                filt[y][1 + i] = (unsigned char)(v - pred);
            }
        }
        unsigned char trns[6] = {0, orig[0][0], 0, orig[0][1], 0, orig[0][2]};
        size_t len = 0;
        unsigned char *png = make_png(4, 5, 8, 2, 0, NULL, 0, trns, 6, &filt[0][0], sizeof filt, &len);
        pic_rgba img;
        assert(pic_image_decode(png, len, &img) == 0 && img.w == 4 && img.h == 5);
        assert(img.px[3] == 0); /* pixel (0,0) matched tRNS */
        for (int y = 0; y < 5; y++) {
            for (int x = 0; x < 4; x++) {
                unsigned char *p = img.px + (y * 4 + x) * 4;
                assert(p[0] == orig[y][x * 3] && p[1] == orig[y][x * 3 + 1] && p[2] == orig[y][x * 3 + 2]);
            }
        }
        pic_rgba_free(&img);
        free(png);
    }
    /* 5. Adam7 interlaced 9x9 RGBA PNG. */
    {
        static const int xo[7] = {0, 4, 0, 2, 0, 1, 0}, xs[7] = {8, 8, 4, 4, 2, 2, 1};
        static const int yo[7] = {0, 0, 4, 0, 2, 0, 1}, ys[7] = {8, 8, 8, 4, 4, 2, 2};
        unsigned char expect[9 * 9 * 4];
        tbuf raw = {NULL, 0, 0};
        for (int y = 0; y < 9; y++) {
            for (int x = 0; x < 9; x++) {
                unsigned char *p = expect + (y * 9 + x) * 4;
                p[0] = (unsigned char)(x * 25);
                p[1] = (unsigned char)(y * 25);
                p[2] = (unsigned char)((x + y) * 10);
                p[3] = (unsigned char)(200 + (x & 3) * 10);
            }
        }
        for (int p = 0; p < 7; p++) {
            int pw = (9 - xo[p] + xs[p] - 1) / xs[p];
            int ph = (9 - yo[p] + ys[p] - 1) / ys[p];
            for (int y = 0; y < ph; y++) {
                tb_put(&raw, 0);
                for (int x = 0; x < pw; x++) {
                    int fx = xo[p] + x * xs[p], fy = yo[p] + y * ys[p];
                    tb_write(&raw, expect + (fy * 9 + fx) * 4, 4);
                }
            }
        }
        size_t len = 0;
        unsigned char *png = make_png(9, 9, 8, 6, 1, NULL, 0, NULL, 0, raw.d, raw.len, &len);
        pic_rgba img;
        assert(pic_image_decode(png, len, &img) == 0 && img.w == 9 && img.h == 9);
        assert(memcmp(img.px, expect, sizeof expect) == 0);
        pic_rgba_free(&img);
        free(png);
        free(raw.d);
    }
    /* 6. PNG encode roundtrip (opaque -> color type 2, transparent -> color type 6). */
    {
        unsigned char op[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 128, 64, 32, 255};
        pic_rgba src = {op, 2, 2}, dec;
        unsigned char *enc = NULL;
        size_t enc_len = 0;
        assert(pic_image_encode_png(&src, &enc, &enc_len) == 0);
        assert(enc[25] == 2); /* color type 2 (RGB) for opaque */
        assert(pic_image_decode(enc, enc_len, &dec) == 0 && dec.w == 2 && dec.h == 2);
        assert(memcmp(dec.px, op, 16) == 0);
        pic_rgba_free(&dec);
        free(enc);

        op[3] = 100;
        assert(pic_image_encode_png(&src, &enc, &enc_len) == 0);
        assert(enc[25] == 6); /* color type 6 (RGBA) */
        assert(pic_image_decode(enc, enc_len, &dec) == 0 && dec.w == 2 && dec.h == 2);
        assert(memcmp(dec.px, op, 16) == 0);
        pic_rgba_free(&dec);
        free(enc);
    }
    /* 7. Multi-IDAT PNG with deflate trailer split across IDAT chunks (including 1-byte IDATs). */
    {
        static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
        unsigned char raw[] = {0, 10, 20, 30, 40, 50, 60, 0, 70, 80, 90, 100, 110, 120};
        unsigned char ihdr[13] = {0, 0, 0, 2, 0, 0, 0, 2, 8, 2, 0, 0, 0};
        size_t zlen = 0;
        unsigned char *z = zlib_pack(raw, sizeof raw, &zlen);
        assert(zlen > 4);
        /* Split right before the 4-byte Adler-32 trailer, and again byte-by-byte. */
        for (int mode = 0; mode < 2; mode++) {
            tbuf b = {NULL, 0, 0};
            tb_write(&b, sig, 8);
            tb_png_chunk(&b, "IHDR", ihdr, 13);
            if (mode == 0) {
                tb_png_chunk(&b, "IDAT", z, zlen - 4);
                tb_png_chunk(&b, "IDAT", z + zlen - 4, 4);
            } else {
                for (size_t k = 0; k < zlen; k++) {
                    tb_png_chunk(&b, "IDAT", z + k, 1);
                }
            }
            tb_png_chunk(&b, "IEND", NULL, 0);
            pic_rgba dec;
            assert(pic_image_decode(b.d, b.len, &dec) == 0 && dec.w == 2 && dec.h == 2);
            assert(dec.px[0] == 10 && dec.px[1] == 20 && dec.px[2] == 30 && dec.px[3] == 255);
            assert(dec.px[12] == 100 && dec.px[13] == 110 && dec.px[14] == 120 && dec.px[15] == 255);
            pic_rgba_free(&dec);
            free(b.d);
        }
        free(z);
    }
    puts("PASS: png decode (color types 0/2/3/4/6, depths 1/4/8/16, tRNS, 5 filters, Adam7, multi-IDAT) & encode");
}

/* ---- JPEG tests (baseline, progressive, DRI/RST, EXIF 1..8) --------------------------------- */

static unsigned char *inject_jpeg_exif(const unsigned char *jpg, size_t len, int orient, int big_endian,
                                       size_t *out_len) {
    tbuf b = {NULL, 0, 0};
    unsigned char app1[32];
    size_t p = 0;
    assert(len >= 4 && jpg[0] == 0xff && jpg[1] == 0xd8);
    tb_write(&b, jpg, 2);
    /* APP1 EXIF segment with 1 IFD0 entry: tag 0x0112 (Orientation). */
    app1[p++] = 0xff;
    app1[p++] = 0xe1;
    app1[p++] = 0x00;
    app1[p++] = 30; /* length = 30 (including 2 length bytes) */
    memcpy(app1 + p, "Exif\0\0", 6);
    p += 6;
    if (big_endian) {
        app1[p++] = 'M';
        app1[p++] = 'M';
        app1[p++] = 0;
        app1[p++] = 42;
        app1[p++] = 0;
        app1[p++] = 0;
        app1[p++] = 0;
        app1[p++] = 8;
        app1[p++] = 0;
        app1[p++] = 1; /* 1 entry */
        app1[p++] = 0x01;
        app1[p++] = 0x12;
        app1[p++] = 0;
        app1[p++] = 3;
        app1[p++] = 0;
        app1[p++] = 0;
        app1[p++] = 0;
        app1[p++] = 1;
        app1[p++] = 0;
        app1[p++] = (unsigned char)orient;
        app1[p++] = 0;
        app1[p++] = 0;
    } else {
        app1[p++] = 'I';
        app1[p++] = 'I';
        app1[p++] = 42;
        app1[p++] = 0;
        app1[p++] = 8;
        app1[p++] = 0;
        app1[p++] = 0;
        app1[p++] = 0;
        app1[p++] = 1;
        app1[p++] = 0;
        app1[p++] = 0x12;
        app1[p++] = 0x01;
        app1[p++] = 3;
        app1[p++] = 0;
        app1[p++] = 1;
        app1[p++] = 0;
        app1[p++] = 0;
        app1[p++] = 0;
        app1[p++] = (unsigned char)orient;
        app1[p++] = 0;
        app1[p++] = 0;
        app1[p++] = 0;
    }
    assert(p == 32);
    tb_write(&b, app1, p);
    tb_write(&b, jpg + 2, len - 2);
    *out_len = b.len;
    return b.d;
}

/* Minimal valid progressive (SOF2) 1-component 16x8 JPEG with DRI=1 (RST0) and DC+AC+refine scans. */
static unsigned char *make_progressive_jpeg(size_t *out_len) {
    tbuf b = {NULL, 0, 0};
    /* SOI */
    tb_put(&b, 0xff);
    tb_put(&b, 0xd8);
    /* DQT 0: all 1s */
    tb_put(&b, 0xff);
    tb_put(&b, 0xdb);
    tb_be16(&b, 67);
    tb_put(&b, 0);
    for (int i = 0; i < 64; i++) {
        tb_put(&b, 1);
    }
    /* DRI = 1 */
    tb_put(&b, 0xff);
    tb_put(&b, 0xdd);
    tb_be16(&b, 4);
    tb_be16(&b, 1);
    /* SOF2: 8-bit, 16x8, 1 component (id=1, 1x1, q=0) */
    tb_put(&b, 0xff);
    tb_put(&b, 0xc2);
    tb_be16(&b, 11);
    tb_put(&b, 8);
    tb_be16(&b, 8);
    tb_be16(&b, 16);
    tb_put(&b, 1);
    tb_put(&b, 1);
    tb_put(&b, 0x11);
    tb_put(&b, 0);
    /* DHT DC0: 0->'0' (1 bit), 7->'10' (2 bits), 8->'110' (3 bits) */
    {
        unsigned char bits[16] = {1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        unsigned char vals[3] = {0, 7, 8};
        tb_put(&b, 0xff);
        tb_put(&b, 0xc4);
        tb_be16(&b, 22);
        tb_put(&b, 0x00);
        tb_write(&b, bits, 16);
        tb_write(&b, vals, 3);
    }
    /* DHT AC0: 0x00 (EOB)->'0' (1 bit), 0x01->'10' (2 bits) */
    {
        unsigned char bits[16] = {1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        unsigned char vals[2] = {0x00, 0x01};
        tb_put(&b, 0xff);
        tb_put(&b, 0xc4);
        tb_be16(&b, 21);
        tb_put(&b, 0x10);
        tb_write(&b, bits, 16);
        tb_write(&b, vals, 2);
    }
    /* Scan 1: DC first (Ss=0, Se=0, Ah=0, Al=1).
     * Block 0: sym 8 (code 110) + 8 bits (0xC8 = +200 -> <<1 = +400 -> +50 above 128 = 178).
     * RST0 (resets DC pred to 0).
     * Block 1: sym 8 (code 110) + 8 bits (0x37 = -200 -> <<1 = -400 -> -50 -> 78). */
    tb_put(&b, 0xff);
    tb_put(&b, 0xda);
    tb_be16(&b, 8);
    tb_put(&b, 1);
    tb_put(&b, 1);
    tb_put(&b, 0x00);
    tb_put(&b, 0);
    tb_put(&b, 0);
    tb_put(&b, 0x01); /* Ah=0, Al=1 */
    /* 110 11001000 11111 = 0xD9 0x1F */
    tb_put(&b, 0xd9);
    tb_put(&b, 0x1f);
    /* RST0 */
    tb_put(&b, 0xff);
    tb_put(&b, 0xd0);
    /* 110 00110111 11111 = 0xC6 0xFF 0x00 (stuffed!) -> pad with 1s: 11000110 11111111 = 0xC6 0xFF 0x00 */
    tb_put(&b, 0xc6);
    tb_put(&b, 0xff);
    tb_put(&b, 0x00);

    /* Scan 2: DC refine (Ss=0, Se=0, Ah=1, Al=0): 1 bit per block (1, RST0, 0). */
    tb_put(&b, 0xff);
    tb_put(&b, 0xda);
    tb_be16(&b, 8);
    tb_put(&b, 1);
    tb_put(&b, 1);
    tb_put(&b, 0x00);
    tb_put(&b, 0);
    tb_put(&b, 0);
    tb_put(&b, 0x10); /* Ah=1, Al=0 */
    tb_put(&b, 0x80);
    tb_put(&b, 0xff);
    tb_put(&b, 0xd0);
    tb_put(&b, 0x00);

    /* Scan 3: AC first (Ss=1, Se=63, Ah=0, Al=1): EOB (0) for block 0, RST0, EOB (0) for block 1. */
    tb_put(&b, 0xff);
    tb_put(&b, 0xda);
    tb_be16(&b, 8);
    tb_put(&b, 1);
    tb_put(&b, 1);
    tb_put(&b, 0x00);
    tb_put(&b, 1);
    tb_put(&b, 63);
    tb_put(&b, 0x01);
    tb_put(&b, 0x00);
    tb_put(&b, 0xff);
    tb_put(&b, 0xd0);
    tb_put(&b, 0x00);

    /* Scan 4: AC refine (Ss=1, Se=63, Ah=1, Al=0): EOB (0) for both blocks. */
    tb_put(&b, 0xff);
    tb_put(&b, 0xda);
    tb_be16(&b, 8);
    tb_put(&b, 1);
    tb_put(&b, 1);
    tb_put(&b, 0x00);
    tb_put(&b, 1);
    tb_put(&b, 63);
    tb_put(&b, 0x10);
    tb_put(&b, 0x00);
    tb_put(&b, 0xff);
    tb_put(&b, 0xd0);
    tb_put(&b, 0x00);

    /* EOI */
    tb_put(&b, 0xff);
    tb_put(&b, 0xd9);
    *out_len = b.len;
    return b.d;
}

static void test_jpeg(void) {
    /* 1. Encode -> decode baseline YCbCr 4:2:0 JPEG, including alpha-over-white compositing. */
    {
        unsigned char *px = calloc(32 * 24 * 4, 1);
        assert(px);
        for (int y = 0; y < 24; y++) {
            for (int x = 0; x < 32; x++) {
                unsigned char *p = px + (y * 32 + x) * 4;
                if (x < 16 && y < 12) { /* solid red */
                    p[0] = 240;
                    p[1] = 20;
                    p[2] = 20;
                    p[3] = 255;
                } else if (x >= 16 && y < 12) { /* solid blue */
                    p[0] = 20;
                    p[1] = 30;
                    p[2] = 230;
                    p[3] = 255;
                } else if (x < 16 && y >= 12) { /* fully transparent -> white */
                    p[0] = 0;
                    p[1] = 0;
                    p[2] = 0;
                    p[3] = 0;
                } else { /* solid green */
                    p[0] = 20;
                    p[1] = 210;
                    p[2] = 30;
                    p[3] = 255;
                }
            }
        }
        pic_rgba src = {px, 32, 24}, dec;
        unsigned char *jpg = NULL;
        size_t jlen = 0;
        assert(pic_image_encode_jpeg(&src, 90, &jpg, &jlen) == 0 && jlen > 100);
        assert(pic_image_decode(jpg, jlen, &dec) == 0 && dec.w == 32 && dec.h == 24);
        /* Top-left (4,4) should be reddish */
        {
            unsigned char *p = dec.px + (4 * 32 + 4) * 4;
            assert(p[0] > 200 && p[1] < 50 && p[2] < 50 && p[3] == 255);
        }
        /* Top-right (24,4) should be bluish */
        {
            unsigned char *p = dec.px + (4 * 32 + 24) * 4;
            assert(p[0] < 50 && p[1] < 60 && p[2] > 190);
        }
        /* Bottom-left (4,18) was transparent -> composited over white */
        {
            unsigned char *p = dec.px + (18 * 32 + 4) * 4;
            assert(p[0] > 235 && p[1] > 235 && p[2] > 235);
        }
        /* Bottom-right (24,18) should be greenish */
        {
            unsigned char *p = dec.px + (18 * 32 + 24) * 4;
            assert(p[0] < 60 && p[1] > 180 && p[2] < 60);
        }
        pic_rgba_free(&dec);

        /* 2. EXIF Orientations 1..8 (both LE and BE TIFF) on asymmetric 32x24 image. */
        for (int orient = 1; orient <= 8; orient++) {
            size_t elen = 0;
            unsigned char *ejpg = inject_jpeg_exif(jpg, jlen, orient, orient & 1, &elen);
            assert(pic_image_exif_orientation(ejpg, elen) == orient);
            assert(pic_image_decode(ejpg, elen, &dec) == 0);
            if (orient >= 5) {
                assert(dec.w == 24 && dec.h == 32);
            } else {
                assert(dec.w == 32 && dec.h == 24);
            }
            /* Verify where the red top-left quadrant (4,4) landed for each orientation! */
            int rx = 4, ry = 4;
            switch (orient) {
            case 2: rx = 31 - 4; ry = 4; break;
            case 3: rx = 31 - 4; ry = 23 - 4; break;
            case 4: rx = 4; ry = 23 - 4; break;
            case 5: rx = 4; ry = 4; break;
            case 6: rx = 23 - 4; ry = 4; break;
            case 7: rx = 23 - 4; ry = 31 - 4; break;
            case 8: rx = 4; ry = 31 - 4; break;
            default: break;
            }
            {
                unsigned char *p = dec.px + (ry * dec.w + rx) * 4;
                assert(p[0] > 200 && p[1] < 50 && p[2] < 50);
            }
            pic_rgba_free(&dec);
            free(ejpg);
        }
        free(jpg);
        free(px);
    }

    /* 3. Progressive SOF2 + DRI/RST0 + 1-component grayscale. */
    {
        size_t plen = 0;
        unsigned char *pjpg = make_progressive_jpeg(&plen);
        pic_rgba dec;
        assert(pic_image_decode(pjpg, plen, &dec) == 0 && dec.w == 16 && dec.h == 8);
        /* Left 8x8 block should be brighter (~178), right 8x8 darker (~78). */
        assert(dec.px[0] > 165 && dec.px[0] < 190);
        assert(dec.px[8 * 4] > 65 && dec.px[8 * 4] < 90);
        pic_rgba_free(&dec);
        free(pjpg);
    }
    /* 4. Q=100 high-contrast checkerboard JPEG roundtrip (negative DCT coeffs & max-magnitude clamping). */
    {
        unsigned char *px = calloc(16 * 16 * 4, 1);
        assert(px);
        for (int y = 0; y < 16; y++) {
            for (int x = 0; x < 16; x++) {
                unsigned char *p = px + (y * 16 + x) * 4;
                int hi = ((x >> 3) ^ (y >> 3)) & 1;
                p[0] = hi ? 255 : 0;
                p[1] = hi ? 0 : 255;
                p[2] = hi ? 255 : 0;
                p[3] = 255;
            }
        }
        pic_rgba src = {px, 16, 16}, dec;
        unsigned char *jpg = NULL;
        size_t jlen = 0;
        assert(pic_image_encode_jpeg(&src, 100, &jpg, &jlen) == 0 && jlen > 100);
        assert(pic_image_decode(jpg, jlen, &dec) == 0 && dec.w == 16 && dec.h == 16);
        /* Top-left (2,2) green (0,255,0), top-right (10,2) magenta (255,0,255). */
        assert(dec.px[(2 * 16 + 2) * 4] < 20 && dec.px[(2 * 16 + 2) * 4 + 1] > 235 &&
               dec.px[(2 * 16 + 2) * 4 + 2] < 20);
        assert(dec.px[(2 * 16 + 10) * 4] > 235 && dec.px[(2 * 16 + 10) * 4 + 1] < 20 &&
               dec.px[(2 * 16 + 10) * 4 + 2] > 235);
        pic_rgba_free(&dec);
        free(jpg);
        free(px);
    }
    puts("PASS: jpeg decode (baseline, progressive, DRI/RST, EXIF 1..8, Q=100) & encode");
}

/* ---- GIF tests ------------------------------------------------------------------------------ */

static void test_gif(void) {
    /* 2x2 GIF89a with GCT (0=red, 1=green, 2=blue, 3=transparent) and GCE transparent idx 3. */
    static const unsigned char gif[] = {
        'G',  'I',  'F',  '8',  '9',  'a',
        2,    0,    2,    0,    0x91, 0,    0, /* 2x2, GCT flag, 4 entries */
        255,  0,    0,    0,    255,  0,    0,    0, 255, 0, 0, 0, /* GCT */
        0x21, 0xf9, 4,    0x01, 0,    0,    3,    0, /* GCE: transparent=3 */
        0x2c, 0,    0,    0,    0,    2,    0,    2, 0,   0, /* Image desc */
        2,                                  /* min code size = 2 (clear=4, eoi=5) */
        3,    0x44, 0x09, 0x05,             /* 3-bit codes: 4(clear),0,1,2,3,5(eoi) -> LSB packed: 100 000 001 010 011 101 */
        0,    0x3b                          /* end sub-blocks, trailer */
    };
    /* Verify bit packing of 4,0,1,2,3,5 (3 bits each, LSB first):
     * bits 0..2: 100 (4)
     * bits 3..5: 000 (0)
     * bits 6..8: 001 (1) -> byte0 = 01 000 100 = 0x44
     * bits 9..11: 010 (2) -> bit8=0, bits9..11=010 -> 0100 = 0x04; bits12..14=011 -> 0110 -> byte1 = 0x68? Wait:
     * Let's compute exact bytes! */
    unsigned char gif2[sizeof gif];
    memcpy(gif2, gif, sizeof gif);
    {
        /* LZW bit widths for min_code_size=2: 4(3b), 0(3b), 1(3b->next=7), 2(3b->next=8,cs=4), 3(4b), 5(4b). */
        uint32_t bits = 4U | (0U << 3) | (1U << 6) | (2U << 9) | (3U << 12) | (5U << 16);
        gif2[sizeof gif - 5] = (unsigned char)(bits & 0xffU);
        gif2[sizeof gif - 4] = (unsigned char)((bits >> 8) & 0xffU);
        gif2[sizeof gif - 3] = (unsigned char)((bits >> 16) & 0xffU);
    }
    pic_rgba dec;
    assert(pic_image_decode(gif2, sizeof gif2, &dec) == 0 && dec.w == 2 && dec.h == 2);
    assert(dec.px[0] == 255 && dec.px[1] == 0 && dec.px[2] == 0 && dec.px[3] == 255);
    assert(dec.px[4] == 0 && dec.px[5] == 255 && dec.px[6] == 0 && dec.px[7] == 255);
    assert(dec.px[8] == 0 && dec.px[9] == 0 && dec.px[10] == 255 && dec.px[11] == 255);
    assert(dec.px[15] == 0); /* transparent */
    pic_rgba_free(&dec);

    /* Interlaced 1x9 GIF (tests all 4 Adam/GIF interlace passes: 0,4,2,1). */
    {
        tbuf g = {NULL, 0, 0};
        unsigned char lzw[64];
        uint64_t bb = 0;
        int bc = 0, outn = 0;
        /* codes: clear(4), then 9 pixels (pass0: y=0,8; pass1: y=4; pass2: y=2,6; pass3: y=1,3,5,7), eoi(5). */
        int seq[11] = {4, 0, 1, 2, 0, 1, 2, 0, 1, 2, 5};
        int cs = 3, next = 6;
        for (int i = 0; i < 11; i++) {
            bb |= (uint64_t)seq[i] << bc;
            bc += cs;
            if (i >= 2 && next < 4096) {
                next++;
                if (next == (1 << cs) && cs < 12) {
                    cs++;
                }
            }
            while (bc >= 8) {
                lzw[outn++] = (unsigned char)(bb & 0xffU);
                bb >>= 8;
                bc -= 8;
            }
        }
        if (bc > 0) {
            lzw[outn++] = (unsigned char)(bb & 0xffU);
        }
        tb_write(&g, "GIF89a", 6);
        tb_le16(&g, 1);
        tb_le16(&g, 9);
        tb_put(&g, 0x91);
        tb_put(&g, 0);
        tb_put(&g, 0);
        /* GCT: 0=red, 1=green, 2=blue, 3=white */
        tb_put(&g, 255);
        tb_put(&g, 0);
        tb_put(&g, 0);
        tb_put(&g, 0);
        tb_put(&g, 255);
        tb_put(&g, 0);
        tb_put(&g, 0);
        tb_put(&g, 0);
        tb_put(&g, 255);
        tb_put(&g, 255);
        tb_put(&g, 255);
        tb_put(&g, 255);
        tb_put(&g, 0x2c);
        tb_le16(&g, 0);
        tb_le16(&g, 0);
        tb_le16(&g, 1);
        tb_le16(&g, 9);
        tb_put(&g, 0x40); /* interlaced */
        tb_put(&g, 2);
        tb_put(&g, (unsigned char)outn);
        tb_write(&g, lzw, (size_t)outn);
        tb_put(&g, 0);
        tb_put(&g, 0x3b);
        assert(pic_image_decode(g.d, g.len, &dec) == 0 && dec.w == 1 && dec.h == 9);
        /* y=0 -> idx 0 (red), y=8 -> idx 1 (green), y=4 -> idx 2 (blue), y=2 -> idx 0 (red) */
        assert(dec.px[0 * 4] == 255 && dec.px[8 * 4 + 1] == 255 && dec.px[4 * 4 + 2] == 255 && dec.px[2 * 4] == 255);
        pic_rgba_free(&dec);
        free(g.d);
    }
    puts("PASS: gif decode (GCT, GCE transparency, interlaced)");
}

/* ---- BMP tests ------------------------------------------------------------------------------ */

static unsigned char *make_bmp_24(int w, int h, int top_down, size_t *out_len) {
    tbuf b = {NULL, 0, 0};
    int stride = ((w * 24 + 31) / 32) * 4;
    uint32_t fsz = (uint32_t)(54 + stride * h);
    tb_write(&b, "BM", 2);
    tb_le32(&b, fsz);
    tb_le32(&b, 0);
    tb_le32(&b, 54);
    tb_le32(&b, 40);
    tb_le32(&b, (uint32_t)w);
    tb_le32(&b, (uint32_t)(top_down ? -h : h));
    tb_le16(&b, 1);
    tb_le16(&b, 24);
    tb_le32(&b, 0);
    tb_le32(&b, (uint32_t)(stride * h));
    tb_le32(&b, 0);
    tb_le32(&b, 0);
    tb_le32(&b, 0);
    tb_le32(&b, 0);
    for (int row = 0; row < h; row++) {
        int y = top_down ? row : (h - 1 - row);
        for (int x = 0; x < w; x++) {
            tb_put(&b, (unsigned char)(x * 40)); /* B */
            tb_put(&b, (unsigned char)(y * 50)); /* G */
            tb_put(&b, (unsigned char)(100 + x * 10)); /* R */
        }
        for (int pad = w * 3; pad < stride; pad++) {
            tb_put(&b, 0);
        }
    }
    *out_len = b.len;
    return b.d;
}

static void test_bmp(void) {
    /* 1. 24-bit bottom-up and top-down. */
    for (int td = 0; td <= 1; td++) {
        size_t len = 0;
        unsigned char *bmp = make_bmp_24(3, 2, td, &len);
        pic_rgba dec;
        assert(pic_image_decode(bmp, len, &dec) == 0 && dec.w == 3 && dec.h == 2);
        assert(dec.px[0] == 100 && dec.px[1] == 0 && dec.px[2] == 0 && dec.px[3] == 255);
        assert(dec.px[(1 * 3 + 2) * 4] == 120 && dec.px[(1 * 3 + 2) * 4 + 1] == 50 &&
               dec.px[(1 * 3 + 2) * 4 + 2] == 80);
        pic_rgba_free(&dec);
        free(bmp);
    }
    /* 2. 8-bit indexed BMP. */
    {
        tbuf b = {NULL, 0, 0};
        tb_write(&b, "BM", 2);
        tb_le32(&b, 54 + 8 + 4);
        tb_le32(&b, 0);
        tb_le32(&b, 54 + 8);
        tb_le32(&b, 40);
        tb_le32(&b, 2);
        tb_le32(&b, 1);
        tb_le16(&b, 1);
        tb_le16(&b, 8);
        tb_le32(&b, 0);
        tb_le32(&b, 4);
        tb_le32(&b, 0);
        tb_le32(&b, 0);
        tb_le32(&b, 2);
        tb_le32(&b, 0);
        /* Palette: 0=BGR(10,20,30), 1=BGR(40,50,60) */
        tb_put(&b, 10);
        tb_put(&b, 20);
        tb_put(&b, 30);
        tb_put(&b, 0);
        tb_put(&b, 40);
        tb_put(&b, 50);
        tb_put(&b, 60);
        tb_put(&b, 0);
        /* Row: idx 0, idx 1, 2 pad */
        tb_put(&b, 0);
        tb_put(&b, 1);
        tb_put(&b, 0);
        tb_put(&b, 0);
        pic_rgba dec;
        assert(pic_image_decode(b.d, b.len, &dec) == 0 && dec.w == 2 && dec.h == 1);
        assert(dec.px[0] == 30 && dec.px[1] == 20 && dec.px[2] == 10 && dec.px[3] == 255);
        assert(dec.px[4] == 60 && dec.px[5] == 50 && dec.px[6] == 40 && dec.px[7] == 255);
        pic_rgba_free(&dec);
        free(b.d);
    }
    /* 3. 32-bit BI_BITFIELDS (DIB 56) with alpha mask. */
    {
        tbuf b = {NULL, 0, 0};
        tb_write(&b, "BM", 2);
        tb_le32(&b, 14 + 56 + 4);
        tb_le32(&b, 0);
        tb_le32(&b, 14 + 56);
        tb_le32(&b, 56);
        tb_le32(&b, 1);
        tb_le32(&b, 1);
        tb_le16(&b, 1);
        tb_le16(&b, 32);
        tb_le32(&b, 3); /* BI_BITFIELDS */
        tb_le32(&b, 4);
        tb_le32(&b, 0);
        tb_le32(&b, 0);
        tb_le32(&b, 0);
        tb_le32(&b, 0);
        tb_le32(&b, 0x00ff0000U); /* R */
        tb_le32(&b, 0x0000ff00U); /* G */
        tb_le32(&b, 0x000000ffU); /* B */
        tb_le32(&b, 0xff000000U); /* A */
        tb_le32(&b, 0x80112233U); /* A=0x80, R=0x11, G=0x22, B=0x33 */
        pic_rgba dec;
        assert(pic_image_decode(b.d, b.len, &dec) == 0 && dec.w == 1 && dec.h == 1);
        assert(dec.px[0] == 0x11 && dec.px[1] == 0x22 && dec.px[2] == 0x33 && dec.px[3] == 0x80);
        pic_rgba_free(&dec);
        free(b.d);
    }
    puts("PASS: bmp decode (8/24/32-bit, top-down/bottom-up, BI_BITFIELDS)");
}

/* ---- WebP VP8L lossless tests --------------------------------------------------------------- */

typedef struct {
    tbuf b;
    uint64_t bits;
    int nbits;
} lsb_bw;

static void lbw_put(lsb_bw *w, uint32_t v, int n) {
    w->bits |= (uint64_t)(v & ((1U << n) - 1U)) << w->nbits;
    w->nbits += n;
    while (w->nbits >= 8) {
        tb_put(&w->b, (unsigned char)(w->bits & 0xffU));
        w->bits >>= 8;
        w->nbits -= 8;
    }
}

static void lbw_flush(lsb_bw *w) {
    if (w->nbits > 0) {
        tb_put(&w->b, (unsigned char)(w->bits & 0xffU));
        w->bits = 0;
        w->nbits = 0;
    }
}

/* Writes a 1-symbol simple VP8L prefix code. */
static void lbw_simple1(lsb_bw *w, int sym) {
    lbw_put(w, 1, 1); /* simple */
    lbw_put(w, 0, 1); /* 1 symbol */
    if (sym <= 1) {
        lbw_put(w, 0, 1); /* 1-bit sym */
        lbw_put(w, (uint32_t)sym, 1);
    } else {
        lbw_put(w, 1, 1); /* 8-bit sym */
        lbw_put(w, (uint32_t)sym, 8);
    }
}

static void test_webp(void) {
    /* 1. VP8L 2x2 solid RGBA(50, 100, 150, 200) with SubtractGreen transform!
     * Stored R' = (50 - 100) & 255 = 206, G = 100, B' = (150 - 100) & 255 = 50, A = 200. */
    lsb_bw bw;
    memset(&bw, 0, sizeof bw);
    tb_put(&bw.b, 0x2f);
    lbw_put(&bw, 1, 14); /* w - 1 = 1 -> w = 2 */
    lbw_put(&bw, 1, 14); /* h - 1 = 1 -> h = 2 */
    lbw_put(&bw, 1, 1);  /* alpha_is_used */
    lbw_put(&bw, 0, 3);  /* version 0 */
    /* Transform: SubtractGreen (type 2) */
    lbw_put(&bw, 1, 1); /* has transform */
    lbw_put(&bw, 2, 2); /* subtract green */
    lbw_put(&bw, 0, 1); /* no more transforms */
    /* No color cache, no meta Huffman */
    lbw_put(&bw, 0, 1);
    lbw_put(&bw, 0, 1);
    /* 5 simple 1-symbol Huffman trees: G=100, R'=206, B'=50, A=200, Dist=0 */
    lbw_simple1(&bw, 100);
    lbw_simple1(&bw, 206);
    lbw_simple1(&bw, 50);
    lbw_simple1(&bw, 200);
    lbw_simple1(&bw, 0);
    lbw_flush(&bw);

    /* Wrap in RIFF WEBP VP8L */
    tbuf riff = {NULL, 0, 0};
    uint32_t csz = (uint32_t)bw.b.len;
    uint32_t rsz = 4 + 8 + csz + (csz & 1U);
    tb_write(&riff, "RIFF", 4);
    tb_le32(&riff, rsz);
    tb_write(&riff, "WEBP", 4);
    tb_write(&riff, "VP8L", 4);
    tb_le32(&riff, csz);
    tb_write(&riff, bw.b.d, bw.b.len);
    if (csz & 1U) {
        tb_put(&riff, 0);
    }

    pic_rgba dec;
    assert(pic_image_decode(riff.d, riff.len, &dec) == 0 && dec.w == 2 && dec.h == 2);
    for (int i = 0; i < 4; i++) {
        assert(dec.px[i * 4] == 50 && dec.px[i * 4 + 1] == 100 && dec.px[i * 4 + 2] == 150 && dec.px[i * 4 + 3] == 200);
    }
    pic_rgba_free(&dec);
    free(bw.b.d);
    free(riff.d);

    /* 2. VP8L Predictor transform (mode 3 = TR) verifying RFC 9649 §3.7.1 right-edge TR = px[row].
     * 2x2 image with 1x1 predictor block (bits=2, sub-image mode=3 in green channel):
     * Stored residuals (G,R,B,A):
     *   (0,0): (20, 10, 30, 0)  -> + 0xff000000 = RGBA(10, 20, 30, 255)
     *   (1,0): (30, 30, 30, 0)  -> + L(10,20,30,255) = RGBA(40, 50, 60, 255)
     *   (0,1): (60, 60, 60, 0)  -> + T(10,20,30,255) = RGBA(70, 80, 90, 255)
     *   (1,1): (0, 0, 0, 0)     -> + TR; at right edge x=1, TR must be px[row] = (0,1) = RGBA(70, 80, 90, 255)! */
    {
        lsb_bw pbw;
        memset(&pbw, 0, sizeof pbw);
        tb_put(&pbw.b, 0x2f);
        lbw_put(&pbw, 1, 14); /* w = 2 */
        lbw_put(&pbw, 1, 14); /* h = 2 */
        lbw_put(&pbw, 1, 1);  /* alpha_is_used */
        lbw_put(&pbw, 0, 3);  /* version 0 */
        /* Transform: Predictor (type 0), bits = 2 (stored 0 -> 0+2), 1x1 sub-image with G=3 (mode 3 = TR). */
        lbw_put(&pbw, 1, 1);
        lbw_put(&pbw, 0, 2);
        lbw_put(&pbw, 0, 3);
        lbw_put(&pbw, 0, 1); /* sub-image: no color cache */
        lbw_simple1(&pbw, 3); /* G = 3 (mode 3 = TR) */
        lbw_simple1(&pbw, 0); /* R */
        lbw_simple1(&pbw, 0); /* B */
        lbw_simple1(&pbw, 0); /* A */
        lbw_simple1(&pbw, 0); /* Dist */
        lbw_put(&pbw, 0, 1); /* no more transforms */
        /* Main image: no color cache, no meta Huffman.
         * Use normal 2-bit fixed-length Huffman trees for 4 distinct values in G, R, B, and 1-sym 0 for A and Dist.
         * Easier: simple 2-symbol codes (bit 0 -> s0, bit 1 -> s1) where residuals use {0, 60}:
         *   (0,0): R=0, G=0, B=0, A=0   -> (0, 0, 0, 255)
         *   (1,0): R=0, G=0, B=0, A=0   -> (0, 0, 0, 255)
         *   (0,1): R=60, G=60, B=60, A=0 -> + T(0,0,0,255) = (60, 60, 60, 255)
         *   (1,1): R=0, G=0, B=0, A=0   -> + TR = px[row] = (60, 60, 60, 255) (vs bug: px[0]=(0,0,0,255))! */
        lbw_put(&pbw, 0, 1); /* no color cache */
        lbw_put(&pbw, 0, 1); /* no meta huffman */
        /* Simple 2-sym code {0, 60}: simple=1, nsym=2(bit=1), is8=0(s0=0), s1=60(8 bits). */
        for (int ch = 0; ch < 3; ch++) {
            lbw_put(&pbw, 1, 1);
            lbw_put(&pbw, 1, 1);
            lbw_put(&pbw, 0, 1);
            lbw_put(&pbw, 0, 1);
            lbw_put(&pbw, 60, 8);
        }
        lbw_simple1(&pbw, 0); /* A = 0 */
        lbw_simple1(&pbw, 0); /* Dist = 0 */
        /* Pixel (0,0): G=0(0), R=0(0), B=0(0) */
        lbw_put(&pbw, 0, 1);
        lbw_put(&pbw, 0, 1);
        lbw_put(&pbw, 0, 1);
        /* Pixel (1,0): G=0(0), R=0(0), B=0(0) */
        lbw_put(&pbw, 0, 1);
        lbw_put(&pbw, 0, 1);
        lbw_put(&pbw, 0, 1);
        /* Pixel (0,1): G=60(1), R=60(1), B=60(1) */
        lbw_put(&pbw, 1, 1);
        lbw_put(&pbw, 1, 1);
        lbw_put(&pbw, 1, 1);
        /* Pixel (1,1): G=0(0), R=0(0), B=0(0) -> must inherit TR = px[row] = (60,60,60,255)! */
        lbw_put(&pbw, 0, 1);
        lbw_put(&pbw, 0, 1);
        lbw_put(&pbw, 0, 1);
        lbw_flush(&pbw);

        tbuf priff = {NULL, 0, 0};
        uint32_t pcsz = (uint32_t)pbw.b.len;
        uint32_t prsz = 4 + 8 + pcsz + (pcsz & 1U);
        tb_write(&priff, "RIFF", 4);
        tb_le32(&priff, prsz);
        tb_write(&priff, "WEBP", 4);
        tb_write(&priff, "VP8L", 4);
        tb_le32(&priff, pcsz);
        tb_write(&priff, pbw.b.d, pbw.b.len);
        if (pcsz & 1U) {
            tb_put(&priff, 0);
        }
        assert(pic_image_decode(priff.d, priff.len, &dec) == 0 && dec.w == 2 && dec.h == 2);
        assert(dec.px[0] == 0 && dec.px[1] == 0 && dec.px[2] == 0 && dec.px[3] == 255);
        assert(dec.px[8] == 60 && dec.px[9] == 60 && dec.px[10] == 60 && dec.px[11] == 255);
        assert(dec.px[12] == 60 && dec.px[13] == 60 && dec.px[14] == 60 && dec.px[15] == 255);
        pic_rgba_free(&dec);
        free(pbw.b.d);
        free(priff.d);
    }

    /* 3. Lossy VP8 header: pic_image_decode returns -1 cleanly; pic_image_process passes through if small. */
    {
        static const unsigned char vp8[] = {'R', 'I', 'F', 'F', 22, 0, 0, 0, 'W', 'E', 'B', 'P', 'V', 'P', '8', ' ',
                                            10,  0,   0,   0,   0x10, 0, 0, 0x9d, 0x01, 0x2a, 40, 0, 30, 0};
        pic_rgba dummy;
        pic_image_result res;
        assert(pic_image_decode(vp8, sizeof vp8, &dummy) == -1);
        assert(pic_image_process(vp8, sizeof vp8, NULL, 1, &res, NULL, 0) == PIC_IMAGE_OK);
        assert(res.owned == NULL && res.width == 40 && res.height == 30 && strcmp(res.mime, "image/webp") == 0);
        pic_image_result_free(&res);

        /* Oversized lossy VP8 (> 2000px): degrades cleanly to PIC_IMAGE_TOO_LARGE. */
        unsigned char big_vp8[sizeof vp8];
        memcpy(big_vp8, vp8, sizeof vp8);
        big_vp8[26] = (unsigned char)(3000 & 0xff);
        big_vp8[27] = (unsigned char)(3000 >> 8);
        assert(pic_image_process(big_vp8, sizeof big_vp8, NULL, 1, &res, NULL, 0) == PIC_IMAGE_TOO_LARGE);
        pic_image_result_free(&res);
    }
    puts("PASS: webp vp8l lossless decode (with subtract-green) & lossy vp8 fallback");
}

/* ---- Scaler tests (premultiplied alpha, Lanczos-3, >2x area filter) ------------------------- */

static void test_scaler(void) {
    /* Premultiplied alpha halo check: left half opaque pure red (255,0,0,255),
     * right half fully transparent black (0,0,0,0). Downscaled 8x4 -> 4x2 (Lanczos-3)
     * and 16x8 -> 4x2 (area filter): every pixel with non-zero alpha MUST stay pure red (no dark halo!). */
    for (int pass = 0; pass < 2; pass++) {
        int sw = pass == 0 ? 8 : 16, sh = pass == 0 ? 4 : 8;
        unsigned char *px = calloc((size_t)(sw * sh * 4), 1);
        assert(px);
        for (int y = 0; y < sh; y++) {
            for (int x = 0; x < sw / 2; x++) {
                unsigned char *p = px + (y * sw + x) * 4;
                p[0] = 255;
                p[1] = 0;
                p[2] = 0;
                p[3] = 255;
            }
        }
        pic_rgba src = {px, sw, sh}, dst;
        assert(pic_image_scale(&src, 4, 2, &dst) == 0 && dst.w == 4 && dst.h == 2);
        for (int i = 0; i < 8; i++) {
            unsigned char *p = dst.px + i * 4;
            if (p[3] > 10) {
                assert(p[0] >= 250 && p[1] == 0 && p[2] == 0); /* zero dark halo! */
            }
        }
        pic_rgba_free(&dst);
        free(px);
    }
    puts("PASS: premultiplied-alpha scaler (Lanczos-3 & >2x area filter, zero dark halos)");
}

/* ---- pic_image_process & pic_image_prepare_ex tests ----------------------------------------- */

static void test_process_and_prepare(void) {
    /* 1. BMP -> PNG conversion with exact Pi hint (both auto_resize=1 and auto_resize=0). */
    {
        size_t blen = 0;
        unsigned char *bmp = make_bmp_24(4, 3, 0, &blen);
        pic_image_result res;
        assert(pic_image_process(bmp, blen, NULL, 1, &res, NULL, 0) == PIC_IMAGE_OK);
        assert(strcmp(res.mime, "image/png") == 0 && res.owned != NULL && res.width == 4 && res.height == 3 &&
               !res.was_resized);
        assert(strcmp(res.hint, "[Image converted from image/bmp to image/png.]") == 0);
        pic_rgba dec;
        assert(pic_image_decode(res.data, res.len, &dec) == 0 && dec.w == 4 && dec.h == 3);
        pic_rgba_free(&dec);
        pic_image_result_free(&res);

        assert(pic_image_process(bmp, blen, NULL, 0, &res, NULL, 0) == PIC_IMAGE_OK);
        assert(strcmp(res.mime, "image/png") == 0 &&
               strcmp(res.hint, "[Image converted from image/bmp to image/png.]") == 0);
        pic_image_result_free(&res);
        free(bmp);
    }

    /* 2. Downscale > 2000x2000 (2400x1200 -> 2000x1000) with exact Pi dimension note. */
    {
        int w = 2400, h = 1200;
        unsigned char *px = calloc((size_t)w * (size_t)h * 4, 1);
        assert(px);
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                unsigned char *p = px + ((size_t)y * (size_t)w + (size_t)x) * 4;
                p[0] = (unsigned char)(x & 0xff);
                p[1] = (unsigned char)(y & 0xff);
                p[2] = 120;
                p[3] = 255;
            }
        }
        pic_rgba src = {px, w, h}, dec;
        unsigned char *png = NULL;
        size_t plen = 0;
        assert(pic_image_encode_png(&src, &png, &plen) == 0);
        free(px);

        pic_image_result res;
        assert(pic_image_process(png, plen, NULL, 1, &res, NULL, 0) == PIC_IMAGE_OK);
        assert(res.was_resized == 1 && res.width == 2000 && res.height == 1000 && res.orig_width == 2400 &&
               res.orig_height == 1200);
        assert(((res.len + 2) / 3) * 4 < PIC_IMAGE_MAX_BASE64);
        assert(strcmp(res.hint,
                      "[Image: original 2400x1200, displayed at 2000x1000. Multiply coordinates by 1.20 to map to original image.]") ==
               0);
        assert(pic_image_decode(res.data, res.len, &dec) == 0 && dec.w == 2000 && dec.h == 1000);
        pic_rgba_free(&dec);
        pic_image_result_free(&res);

        /* With auto_resize=0, 2400x1200 is <= 8000 and < 4.5MB so kept unchanged! */
        assert(pic_image_process(png, plen, NULL, 0, &res, NULL, 0) == PIC_IMAGE_OK);
        assert(res.owned == NULL && res.was_resized == 0 && res.width == 2400 && res.height == 1200 && res.hint[0] == '\0');
        pic_image_result_free(&res);
        free(png);
    }

    /* 3. > 4.5MB noisy PNG within 2000x2000 -> compressed below 4.5MB base64! */
    {
        int w = 1600, h = 1600;
        unsigned char *px = malloc((size_t)w * (size_t)h * 4);
        assert(px);
        uint32_t rng = 0x12345678U;
        for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
            rng = rng * 1664525U + 1013904223U;
            px[i * 4] = (unsigned char)(rng >> 24);
            px[i * 4 + 1] = (unsigned char)(rng >> 16);
            px[i * 4 + 2] = (unsigned char)(rng >> 8);
            px[i * 4 + 3] = 255;
        }
        pic_rgba src = {px, w, h}, dec;
        unsigned char *png = NULL;
        size_t plen = 0;
        assert(pic_image_encode_png(&src, &png, &plen) == 0);
        free(px);
        assert(((plen + 2) / 3) * 4 >= PIC_IMAGE_MAX_BASE64);

        pic_image_result res;
        /* auto_resize=0 -> PIC_IMAGE_TOO_LARGE */
        assert(pic_image_process(png, plen, NULL, 0, &res, NULL, 0) == PIC_IMAGE_TOO_LARGE);
        pic_image_result_free(&res);
        /* auto_resize=1 -> re-encoded as JPEG under 4.5MB base64 */
        assert(pic_image_process(png, plen, NULL, 1, &res, NULL, 0) == PIC_IMAGE_OK);
        assert(((res.len + 2) / 3) * 4 < PIC_IMAGE_MAX_BASE64);
        assert(pic_image_decode(res.data, res.len, &dec) == 0 && dec.w == res.width && dec.h == res.height);
        pic_rgba_free(&dec);
        pic_image_result_free(&res);
        free(png);
    }

    /* 4. EXIF orientation 6 on small JPEG: normalized upright when auto_resize=1. */
    {
        unsigned char *px = calloc(24 * 16 * 4, 1);
        assert(px);
        memset(px, 200, 24 * 16 * 4);
        pic_rgba src = {px, 24, 16};
        unsigned char *jpg = NULL;
        size_t jlen = 0, elen = 0;
        assert(pic_image_encode_jpeg(&src, 85, &jpg, &jlen) == 0);
        unsigned char *ejpg = inject_jpeg_exif(jpg, jlen, 6, 0, &elen);
        pic_image_result res;
        assert(pic_image_process(ejpg, elen, NULL, 1, &res, NULL, 0) == PIC_IMAGE_OK);
        assert(res.owned != NULL && res.width == 16 && res.height == 24 && !res.was_resized);
        assert(pic_image_exif_orientation(res.data, res.len) == 1);
        pic_image_result_free(&res);
        free(ejpg);
        free(jpg);
        free(px);
    }

    /* 5. pic_image_prepare_ex with block_images=1 drops all images and appends notice once. */
    {
        size_t blen = 0, n = 2;
        unsigned char *bmp = make_bmp_24(2, 2, 0, &blen);
        pic_image list[2] = {{NULL, bmp, blen, 0, 0}, {NULL, bmp, blen, 0, 0}};
        pic_image_prep prep = {1, 1, NULL, 0};
        char err[128];
        char *text = pic_image_prepare_ex("hello", list, &n, &prep, err, sizeof err);
        assert(text && n == 0 && strcmp(text, "hello\n\nImage reading is disabled.") == 0);
        pic_image_prep_free(&prep);
        free(text);
        free(bmp);
    }
    puts("PASS: pic_image_process & pic_image_prepare_ex (resize, BMP->PNG, EXIF, blockImages)");
}

/* ---- Hostile / corrupt / zip-bomb / huge-dimension tests ------------------------------------ */

static void test_hostile(void) {
    pic_rgba out;
    /* 1. Empty / tiny / garbage. */
    assert(pic_image_decode(NULL, 0, &out) == -1);
    assert(pic_image_decode((const unsigned char *)"", 0, &out) == -1);
    assert(pic_image_decode((const unsigned char *)"hello world", 11, &out) == -1);

    /* 2. Huge dimensions PNG (20000x20000 > 16384 limit, 10000x10000 > 64M pixel limit). */
    {
        unsigned char raw[4] = {0, 0, 0, 0};
        size_t len = 0;
        unsigned char *p1 = make_png(20000, 1, 8, 6, 0, NULL, 0, NULL, 0, raw, 1, &len);
        assert(pic_image_decode(p1, len, &out) == -1);
        free(p1);
        unsigned char *p2 = make_png(10000, 10000, 8, 6, 0, NULL, 0, NULL, 0, raw, 1, &len);
        assert(pic_image_decode(p2, len, &out) == -1);
        free(p2);
    }

    /* 3. PNG zip-bomb: 1x1 RGB claims 4 bytes uncompressed, IDAT inflates to 1MB of zeros! */
    {
        unsigned char *zeros = calloc(1024 * 1024, 1);
        assert(zeros);
        size_t len = 0;
        unsigned char *bomb = make_png(1, 1, 8, 2, 0, NULL, 0, NULL, 0, zeros, 1024 * 1024, &len);
        assert(pic_image_decode(bomb, len, &out) == -1);
        free(bomb);
        free(zeros);
    }

    /* 4. BMP with INT32_MIN height and huge dimensions. */
    {
        unsigned char bad_bmp[54];
        memset(bad_bmp, 0, sizeof bad_bmp);
        bad_bmp[0] = 'B';
        bad_bmp[1] = 'M';
        bad_bmp[10] = 54;
        bad_bmp[14] = 40;
        bad_bmp[18] = 1;
        bad_bmp[25] = 0x80; /* height = INT32_MIN */
        bad_bmp[26] = 1;
        bad_bmp[28] = 24;
        assert(pic_image_decode(bad_bmp, sizeof bad_bmp, &out) == -1);
    }

    /* 5. Hostile JPEG DHT with over-subscribed 1-bit codes (counts[0]=3 and counts[0]=255). */
    for (int bad_cnt = 0; bad_cnt < 2; bad_cnt++) {
        int n = bad_cnt == 0 ? 3 : 255;
        tbuf j = {NULL, 0, 0};
        tb_put(&j, 0xff);
        tb_put(&j, 0xd8);
        tb_put(&j, 0xff);
        tb_put(&j, 0xc4);
        tb_be16(&j, (uint16_t)(2 + 1 + 16 + n));
        tb_put(&j, 0x00);
        tb_put(&j, (unsigned char)n);
        for (int i = 1; i < 16; i++) {
            tb_put(&j, 0);
        }
        for (int i = 0; i < n; i++) {
            tb_put(&j, (unsigned char)i);
        }
        tb_put(&j, 0xff);
        tb_put(&j, 0xd9);
        assert(pic_image_decode(j.d, j.len, &out) == -1);
        free(j.d);
    }

    /* 6. Hostile GIF with tiny canvas (1x1) and huge image descriptor (65535x65535). */
    {
        static const unsigned char huge_gif[] = {
            'G',  'I',  'F',  '8',  '9',  'a',
            1,    0,    1,    0,    0x80, 0,    0,
            0,    0,    0,    255,  255,  255,
            0x2c, 0,    0,    0,    0,    0xff, 0xff, 0xff, 0xff, 0x00,
            2,    1,    0x04, 0,    0x3b};
        assert(pic_image_decode(huge_gif, sizeof huge_gif, &out) == -1);
    }

    /* 7. Declared MIME matching: reject "image/bmpfoo", accept " image/bmp ; charset=binary". */
    {
        size_t blen = 0;
        unsigned char *bmp = make_bmp_24(2, 2, 0, &blen);
        pic_image_result res;
        assert(pic_image_process(bmp, blen, "image/bmpfoo", 1, &res, NULL, 0) == PIC_IMAGE_MISMATCH);
        assert(pic_image_process(bmp, blen, " image/bmp ; charset=binary", 1, &res, NULL, 0) == PIC_IMAGE_OK);
        pic_image_result_free(&res);
        free(bmp);
    }

    /* 8. Truncated prefixes of every valid format (under ASan/UBSan). */
    {
        unsigned char px[16] = {10, 20, 30, 255, 40, 50, 60, 255, 70, 80, 90, 255, 100, 110, 120, 255};
        pic_rgba src = {px, 2, 2};
        unsigned char *png = NULL, *jpg = NULL, *bmp = NULL;
        size_t plen = 0, jlen = 0, blen = 0;
        assert(pic_image_encode_png(&src, &png, &plen) == 0);
        assert(pic_image_encode_jpeg(&src, 80, &jpg, &jlen) == 0);
        bmp = make_bmp_24(2, 2, 0, &blen);
        for (size_t k = 0; k < plen; k++) {
            unsigned char *exact = malloc(k ? k : 1);
            assert(exact);
            if (k) {
                memcpy(exact, png, k);
            }
            if (pic_image_decode(exact, k, &out) == 0) {
                pic_rgba_free(&out);
            }
            free(exact);
        }
        for (size_t k = 0; k < jlen; k++) {
            unsigned char *exact = malloc(k ? k : 1);
            assert(exact);
            if (k) {
                memcpy(exact, jpg, k);
            }
            if (pic_image_decode(exact, k, &out) == 0) {
                pic_rgba_free(&out);
            }
            free(exact);
        }
        for (size_t k = 0; k < blen; k++) {
            unsigned char *exact = malloc(k ? k : 1);
            assert(exact);
            if (k) {
                memcpy(exact, bmp, k);
            }
            if (pic_image_decode(exact, k, &out) == 0) {
                pic_rgba_free(&out);
            }
            free(exact);
        }
        free(png);
        free(jpg);
        free(bmp);
    }
    puts("PASS: hostile inputs (zip-bomb, huge dims, INT32_MIN BMP, all truncated prefixes)");
}

int main(void) {
    pic_image_codec_register(&pic_image_codec);
    test_png();
    test_jpeg();
    test_gif();
    test_bmp();
    test_webp();
    test_scaler();
    test_process_and_prepare();
    test_hostile();
    puts("PASS: test_image");
    return 0;
}
