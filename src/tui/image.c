/* Terminal image previews; see tui/image.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include "tui/image.h"

#include "../image.h"

#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

#define TIMG_CHUNK_SIZE 4096
#define TIMG_DEFAULT_CELL_W 9
#define TIMG_DEFAULT_CELL_H 18
#define TIMG_MAX_COLS 44
#define TIMG_MAX_ROWS 12
#define TIMG_PREVIEW_MAX_PX 480
#define TIMG_CACHE_CAP 16
#define TIMG_CACHE_MAX_BYTES (32u * 1024u * 1024u)
#define TIMG_META_PREFIX "\x1b_Pimg:"

/* ---- ASCII case-insensitive helpers ------------------------------------ */

static int timg_lower(unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }

static int timg_eq_ci(const char *a, const char *b) {
    if (!a || !b) {
        return 0;
    }
    while (*a && *b) {
        if (timg_lower((unsigned char)*a) != timg_lower((unsigned char)*b)) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int timg_starts_ci(const char *s, const char *prefix) {
    if (!s || !prefix) {
        return 0;
    }
    while (*prefix) {
        if (!*s || timg_lower((unsigned char)*s) != timg_lower((unsigned char)*prefix)) {
            return 0;
        }
        s++;
        prefix++;
    }
    return 1;
}

static int timg_contains_ci(const char *hay, const char *needle) {
    size_t nlen;
    if (!hay || !needle || !*needle) {
        return 0;
    }
    nlen = strlen(needle);
    for (size_t i = 0; hay[i]; i++) {
        size_t j = 0;
        while (j < nlen && hay[i + j] && timg_lower((unsigned char)hay[i + j]) == timg_lower((unsigned char)needle[j])) {
            j++;
        }
        if (j == nlen) {
            return 1;
        }
    }
    return 0;
}

static int timg_nonempty(const char *name) {
    const char *v = getenv(name);
    return v != NULL && v[0] != '\0';
}

/* ---- protocol detection & cell size ------------------------------------ */

int tui_image_detect(void) {
    const char *override = getenv("PI_IMAGE_PROTOCOL");
    const char *term = getenv("TERM");
    const char *tp = getenv("TERM_PROGRAM");

    if (override && *override) {
        if (timg_eq_ci(override, "kitty")) {
            return TUI_IMG_KITTY;
        }
        if (timg_eq_ci(override, "iterm2")) {
            return TUI_IMG_ITERM2;
        }
        if (timg_eq_ci(override, "none") || strcmp(override, "0") == 0) {
            return TUI_IMG_NONE;
        }
    }

    if (timg_nonempty("TMUX") || timg_starts_ci(term, "tmux") || timg_starts_ci(term, "screen")) {
        return TUI_IMG_NONE;
    }

    if (timg_eq_ci(tp, "herdr") || timg_eq_ci(tp, "rex") || timg_eq_ci(tp, "kitty") || timg_eq_ci(tp, "ghostty") ||
        timg_eq_ci(tp, "wezterm") || timg_eq_ci(tp, "warpterminal")) {
        return TUI_IMG_KITTY;
    }
    if (timg_eq_ci(tp, "orca") && timg_eq_ci(getenv("ORCA_IMAGE_PROTOCOL"), "kitty")) {
        return TUI_IMG_KITTY;
    }
    if (timg_nonempty("KITTY_WINDOW_ID") || timg_nonempty("GHOSTTY_RESOURCES_DIR") || timg_nonempty("WEZTERM_PANE") ||
        timg_nonempty("WARP_SESSION_ID") || timg_nonempty("WARP_TERMINAL_SESSION_UUID") ||
        timg_contains_ci(term, "ghostty")) {
        return TUI_IMG_KITTY;
    }

    if (timg_nonempty("ITERM_SESSION_ID") || timg_eq_ci(tp, "iterm.app")) {
        return TUI_IMG_ITERM2;
    }

    return TUI_IMG_NONE;
}

void tui_image_cell_px(int fd, int *cw, int *ch) {
    int w = TIMG_DEFAULT_CELL_W;
    int h = TIMG_DEFAULT_CELL_H;
    if (fd >= 0) {
        struct winsize ws;
        memset(&ws, 0, sizeof ws);
        if (ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0 && ws.ws_xpixel > 0 && ws.ws_ypixel > 0) {
            int px_w = (int)(ws.ws_xpixel / ws.ws_col);
            int px_h = (int)(ws.ws_ypixel / ws.ws_row);
            if (px_w < 4) {
                px_w = 4;
            } else if (px_w > 64) {
                px_w = 64;
            }
            if (px_h < 8) {
                px_h = 8;
            } else if (px_h > 128) {
                px_h = 128;
            }
            w = px_w;
            h = px_h;
        }
    }
    if (cw) {
        *cw = w;
    }
    if (ch) {
        *ch = h;
    }
}

/* ---- aspect-ratio cell geometry ---------------------------------------- */

static int timg_choose_less_distorted(int upper, double ideal) {
    double u_dist, l_dist;
    int lower;
    if (upper <= 1 || ideal <= 0.0) {
        return upper < 1 ? 1 : upper;
    }
    lower = upper - 1;
    u_dist = (double)upper / ideal;
    if (u_dist < 1.0) {
        u_dist = 1.0 / u_dist;
    }
    l_dist = (double)lower / ideal;
    if (l_dist < 1.0) {
        l_dist = 1.0 / l_dist;
    }
    return l_dist < u_dist ? lower : upper;
}

void tui_image_fit_cells(long w, long h, int cw, int ch, int max_cols, int max_rows, int optimize_aspect,
                         int *out_cols, int *out_rows) {
    double w_scale, h_scale, scale, sw, sh;
    int cols, rows;

    if (max_cols < 1) {
        max_cols = 1;
    }
    if (max_rows < 1) {
        max_rows = 1;
    }
    if (cw < 1) {
        cw = TIMG_DEFAULT_CELL_W;
    }
    if (ch < 1) {
        ch = TIMG_DEFAULT_CELL_H;
    }
    if (w < 1) {
        w = 800;
    }
    if (h < 1) {
        h = 600;
    }

    w_scale = ((double)max_cols * (double)cw) / (double)w;
    h_scale = ((double)max_rows * (double)ch) / (double)h;
    scale = w_scale < h_scale ? w_scale : h_scale;
    if (scale > 1.0) {
        scale = 1.0;
    }

    sw = (double)w * scale;
    sh = (double)h * scale;
    cols = (int)ceil(sw / (double)cw);
    rows = (int)ceil(sh / (double)ch);
    if (cols < 1) {
        cols = 1;
    }
    if (cols > max_cols) {
        cols = max_cols;
    }
    if (rows < 1) {
        rows = 1;
    }
    if (rows > max_rows) {
        rows = max_rows;
    }

    if (optimize_aspect) {
        if (w_scale <= h_scale) {
            double ideal_rows = ((double)cols * (double)cw * (double)h) / ((double)w * (double)ch);
            rows = timg_choose_less_distorted(rows, ideal_rows);
        } else {
            double ideal_cols = ((double)rows * (double)ch * (double)w) / ((double)h * (double)cw);
            cols = timg_choose_less_distorted(cols, ideal_cols);
        }
        if (cols < 1) {
            cols = 1;
        }
        if (cols > max_cols) {
            cols = max_cols;
        }
        if (rows < 1) {
            rows = 1;
        }
        if (rows > max_rows) {
            rows = max_rows;
        }
    }

    if (out_cols) {
        *out_cols = cols;
    }
    if (out_rows) {
        *out_rows = rows;
    }
}

/* ---- Kitty PNG transcoding LRU cache ----------------------------------- */

typedef struct {
    uint64_t h1, h2;
    size_t src_len;
    int max_w, max_h;
    unsigned char *png;
    size_t png_len;
    int w, h;
    int failed;
    int used;
} timg_cache_entry;

static timg_cache_entry timg_cache[TIMG_CACHE_CAP];
static size_t timg_cache_n;
static size_t timg_cache_bytes;
static unsigned timg_next_kitty_id = 1;

static void timg_hash_bytes(const unsigned char *data, size_t len, uint64_t *h1, uint64_t *h2) {
    uint64_t a = 14695981039346656037ULL;
    uint64_t b = 5381ULL;
    for (size_t i = 0; i < len; i++) {
        a = (a ^ data[i]) * 1099511628211ULL;
        b = ((b << 5) + b) ^ (uint64_t)(data[i] + 0x9e3779b9U);
    }
    *h1 = a;
    *h2 = b;
}

static void timg_cache_evict_last(void) {
    if (timg_cache_n == 0) {
        return;
    }
    timg_cache_n--;
    if (timg_cache[timg_cache_n].png) {
        timg_cache_bytes -= timg_cache[timg_cache_n].png_len;
        free(timg_cache[timg_cache_n].png);
    }
    memset(&timg_cache[timg_cache_n], 0, sizeof timg_cache[timg_cache_n]);
}

void tui_image_cache_clear(void) {
    while (timg_cache_n > 0) {
        timg_cache_evict_last();
    }
    timg_cache_bytes = 0;
}

/* Returns a borrowed pointer to cached PNG bytes (or NULL on failure). */
static const unsigned char *timg_transcode_png(const unsigned char *data, size_t len, int max_w, int max_h,
                                               size_t *out_len, int *out_w, int *out_h) {
    uint64_t h1, h2;
    unsigned char *png = NULL;
    size_t png_len = 0;
    int w = 0, h = 0, failed = 0;
    timg_cache_entry e;

    timg_hash_bytes(data, len, &h1, &h2);
    for (size_t i = 0; i < timg_cache_n; i++) {
        if (timg_cache[i].used && timg_cache[i].src_len == len && timg_cache[i].h1 == h1 && timg_cache[i].h2 == h2 &&
            timg_cache[i].max_w == max_w && timg_cache[i].max_h == max_h) {
            if (i > 0) {
                e = timg_cache[i];
                memmove(&timg_cache[1], &timg_cache[0], i * sizeof e);
                timg_cache[0] = e;
            }
            if (timg_cache[0].failed) {
                return NULL;
            }
            *out_len = timg_cache[0].png_len;
            if (out_w) {
                *out_w = timg_cache[0].w;
            }
            if (out_h) {
                *out_h = timg_cache[0].h;
            }
            return timg_cache[0].png;
        }
    }

    if (pic_image_to_png_fit(data, len, max_w, max_h, &png, &png_len, &w, &h) != 0) {
        failed = 1;
    }

    while (timg_cache_n > 0 && (timg_cache_n >= TIMG_CACHE_CAP || (!failed && timg_cache_bytes + png_len > TIMG_CACHE_MAX_BYTES))) {
        timg_cache_evict_last();
    }
    if (!failed && png_len > TIMG_CACHE_MAX_BYTES) {
        /* Still too large to cache; evicting everything wasn't enough, store briefly as sole entry if empty. */
        if (timg_cache_n > 0) {
            timg_cache_evict_last();
        }
    }
    if (timg_cache_n > 0) {
        memmove(&timg_cache[1], &timg_cache[0], timg_cache_n * sizeof timg_cache[0]);
    }
    memset(&timg_cache[0], 0, sizeof timg_cache[0]);
    timg_cache[0].h1 = h1;
    timg_cache[0].h2 = h2;
    timg_cache[0].src_len = len;
    timg_cache[0].max_w = max_w;
    timg_cache[0].max_h = max_h;
    timg_cache[0].png = png;
    timg_cache[0].png_len = png_len;
    timg_cache[0].w = w;
    timg_cache[0].h = h;
    timg_cache[0].failed = failed;
    timg_cache[0].used = 1;
    timg_cache_n++;
    if (!failed) {
        timg_cache_bytes += png_len;
        *out_len = png_len;
        if (out_w) {
            *out_w = w;
        }
        if (out_h) {
            *out_h = h;
        }
        return timg_cache[0].png;
    }
    return NULL;
}

/* ---- protocol encoders ------------------------------------------------- */

unsigned tui_image_next_id(void) {
    unsigned id = timg_next_kitty_id++;
    if (timg_next_kitty_id == 0 || timg_next_kitty_id > 0x7fffffffU) {
        timg_next_kitty_id = 1;
    }
    return id ? id : 1;
}

const char *tui_image_kitty_delete_all(void) { return "\x1b_Ga=d,d=A,q=2\x1b\\"; }

const char *tui_image_kitty_delete_placements(void) { return "\x1b_Ga=d,d=a,q=2\x1b\\"; }

size_t tui_image_kitty_place(unsigned image_id, int cols, int rows, char *out, size_t cap) {
    int n;
    if (!image_id || !out || cap == 0) {
        return 0;
    }
    n = snprintf(out, cap, "\x1b_Ga=p,q=2,C=1");
    if (cols > 0 && n > 0 && (size_t)n < cap) {
        n += snprintf(out + n, cap - (size_t)n, ",c=%d", cols);
    }
    if (rows > 0 && n > 0 && (size_t)n < cap) {
        n += snprintf(out + n, cap - (size_t)n, ",r=%d", rows);
    }
    if (n > 0 && (size_t)n < cap) {
        n += snprintf(out + n, cap - (size_t)n, ",i=%u,p=1\x1b\\", image_id);
    }
    if (n < 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return 0;
    }
    return (size_t)n;
}

typedef struct {
    char *p;
    size_t n, cap;
} timg_buf;

static int timg_buf_add(timg_buf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        char *p;
        while (cap < b->n + n + 1) {
            if (cap > ((size_t)-1) / 2) {
                return -1;
            }
            cap *= 2;
        }
        p = realloc(b->p, cap);
        if (!p) {
            return -1;
        }
        b->p = p;
        b->cap = cap;
    }
    if (n) {
        memcpy(b->p + b->n, s, n);
    }
    b->n += n;
    b->p[b->n] = '\0';
    return 0;
}

char *tui_image_encode_kitty(const unsigned char *png, size_t png_len, int cols, int rows, unsigned image_id) {
    size_t b64_cap, b64_len;
    char *b64;
    char params[128];
    int plen;
    timg_buf out = {NULL, 0, 0};

    if (!png || !png_len) {
        return NULL;
    }
    b64_cap = 4 * ((png_len + 2) / 3) + 1;
    b64 = malloc(b64_cap);
    if (!b64) {
        return NULL;
    }
    b64_len = pic_base64_encode(png, png_len, b64);

    plen = snprintf(params, sizeof params, "a=T,f=100,q=2,C=1");
    if (cols > 0 && plen > 0 && (size_t)plen < sizeof params) {
        plen += snprintf(params + plen, sizeof params - (size_t)plen, ",c=%d", cols);
    }
    if (rows > 0 && plen > 0 && (size_t)plen < sizeof params) {
        plen += snprintf(params + plen, sizeof params - (size_t)plen, ",r=%d", rows);
    }
    if (image_id > 0 && plen > 0 && (size_t)plen < sizeof params) {
        plen += snprintf(params + plen, sizeof params - (size_t)plen, ",i=%u", image_id);
    }

    if (b64_len <= TIMG_CHUNK_SIZE) {
        if (timg_buf_add(&out, "\x1b_G", 3) != 0 || timg_buf_add(&out, params, strlen(params)) != 0 ||
            timg_buf_add(&out, ";", 1) != 0 || timg_buf_add(&out, b64, b64_len) != 0 ||
            timg_buf_add(&out, "\x1b\\", 2) != 0) {
            free(out.p);
            free(b64);
            return NULL;
        }
    } else {
        size_t off = 0;
        int first = 1;
        while (off < b64_len) {
            size_t chunk = b64_len - off;
            int last;
            if (chunk > TIMG_CHUNK_SIZE) {
                chunk = TIMG_CHUNK_SIZE;
            }
            last = (off + chunk >= b64_len);
            if (first) {
                if (timg_buf_add(&out, "\x1b_G", 3) != 0 || timg_buf_add(&out, params, strlen(params)) != 0 ||
                    timg_buf_add(&out, ",m=1;", 5) != 0 || timg_buf_add(&out, b64 + off, chunk) != 0 ||
                    timg_buf_add(&out, "\x1b\\", 2) != 0) {
                    free(out.p);
                    free(b64);
                    return NULL;
                }
                first = 0;
            } else if (last) {
                if (timg_buf_add(&out, "\x1b_Gm=0;", 7) != 0 || timg_buf_add(&out, b64 + off, chunk) != 0 ||
                    timg_buf_add(&out, "\x1b\\", 2) != 0) {
                    free(out.p);
                    free(b64);
                    return NULL;
                }
            } else {
                if (timg_buf_add(&out, "\x1b_Gm=1;", 7) != 0 || timg_buf_add(&out, b64 + off, chunk) != 0 ||
                    timg_buf_add(&out, "\x1b\\", 2) != 0) {
                    free(out.p);
                    free(b64);
                    return NULL;
                }
            }
            off += chunk;
        }
    }

    free(b64);
    return out.p;
}

char *tui_image_encode_iterm2(const unsigned char *raw, size_t raw_len, int cols, int rows, const char *filename) {
    size_t b64_cap, b64_len;
    char *b64;
    char hdr[256];
    int hlen;
    timg_buf out = {NULL, 0, 0};

    if (!raw || !raw_len) {
        return NULL;
    }
    b64_cap = 4 * ((raw_len + 2) / 3) + 1;
    b64 = malloc(b64_cap);
    if (!b64) {
        return NULL;
    }
    b64_len = pic_base64_encode(raw, raw_len, b64);

    if (rows > 1) {
        char up[32];
        int ulen = snprintf(up, sizeof up, "\x1b[%dA", rows - 1);
        if (ulen > 0 && timg_buf_add(&out, up, (size_t)ulen) != 0) {
            free(out.p);
            free(b64);
            return NULL;
        }
    }

    hlen = snprintf(hdr, sizeof hdr, "\x1b]1337;File=inline=1;size=%zu", raw_len);
    if (cols > 0 && hlen > 0 && (size_t)hlen < sizeof hdr) {
        hlen += snprintf(hdr + hlen, sizeof hdr - (size_t)hlen, ";width=%d", cols);
    }
    if (rows > 0 && hlen > 0 && (size_t)hlen < sizeof hdr) {
        hlen += snprintf(hdr + hlen, sizeof hdr - (size_t)hlen, ";height=%d", rows);
    }
    if (hlen > 0 && (size_t)hlen < sizeof hdr) {
        hlen += snprintf(hdr + hlen, sizeof hdr - (size_t)hlen, ";preserveAspectRatio=1");
    }
    if (timg_buf_add(&out, hdr, strlen(hdr)) != 0) {
        free(out.p);
        free(b64);
        return NULL;
    }

    if (filename && *filename) {
        size_t flen = strlen(filename);
        size_t nb_cap = 4 * ((flen + 2) / 3) + 1;
        char *nb = malloc(nb_cap);
        if (!nb) {
            free(out.p);
            free(b64);
            return NULL;
        }
        size_t nb_len = pic_base64_encode((const unsigned char *)filename, flen, nb);
        int bad = timg_buf_add(&out, ";name=", 6) != 0 || timg_buf_add(&out, nb, nb_len) != 0;
        free(nb);
        if (bad) {
            free(out.p);
            free(b64);
            return NULL;
        }
    }

    if (timg_buf_add(&out, ":", 1) != 0 || timg_buf_add(&out, b64, b64_len) != 0 ||
        timg_buf_add(&out, "\x07", 1) != 0) {
        free(out.p);
        free(b64);
        return NULL;
    }

    free(b64);
    return out.p;
}

/* ---- fallback placeholder & render ------------------------------------- */

static void timg_fmt_bytes(size_t bytes, char *out, size_t cap) {
    if (bytes < 1024) {
        (void)snprintf(out, cap, "%zu B", bytes);
    } else if (bytes < 10u * 1024u) {
        (void)snprintf(out, cap, "%.1f KB", (double)bytes / 1024.0);
    } else if (bytes < 1024u * 1024u) {
        (void)snprintf(out, cap, "%zu KB", (bytes + 512) / 1024);
    } else {
        (void)snprintf(out, cap, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    }
}

static void timg_sanitize_text(const char *src, char *dst, size_t cap) {
    size_t o = 0, len;
    if (!cap) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    len = strlen(src);
    for (size_t i = 0; i < len;) {
        uint32_t cp = 0;
        size_t n = tui_utf8_decode(src + i, len - i, &cp);
        /* Drop C0, DEL, C1 (U+0080..U+009F) and invalid UTF-8 bytes (incl. raw 0x80..0x9F). */
        if (cp < 0x20 || cp == 0x7f || (cp >= 0x80 && cp <= 0x9f)) {
            i += n;
            continue;
        }
        if (cp == 0xfffd && !(n == 3 && (unsigned char)src[i] == 0xef && (unsigned char)src[i + 1] == 0xbf &&
                              (unsigned char)src[i + 2] == 0xbd)) {
            i += n;
            continue;
        }
        if (o + n >= cap) {
            break; /* keep whole UTF-8 code points only */
        }
        memcpy(dst + o, src + i, n);
        o += n;
        i += n;
    }
    dst[o] = '\0';
}

size_t tui_image_fallback(const char *mime, long w, long h, size_t bytes, const char *filename, char *out, size_t cap) {
    char clean_name[80] = "", clean_mime[48] = "", sz[32] = "";
    size_t n = 0;
    int sep = 0;

    if (!out || cap == 0) {
        return 0;
    }
    if (filename && *filename) {
        timg_sanitize_text(filename, clean_name, sizeof clean_name);
    }
    if (mime && *mime) {
        timg_sanitize_text(mime, clean_mime, sizeof clean_mime);
    }
    if (bytes > 0) {
        timg_fmt_bytes(bytes, sz, sizeof sz);
    }

    n += (size_t)snprintf(out, cap, "[Image");
    if (n >= cap) {
        return cap - 1;
    }
    if (clean_name[0]) {
        n += (size_t)snprintf(out + n, cap - n, "%s%s", sep++ ? " " : ": ", clean_name);
        if (n >= cap) {
            return cap - 1;
        }
    }
    if (clean_mime[0]) {
        n += (size_t)snprintf(out + n, cap - n, "%s%s", sep++ ? " " : ": ", clean_mime);
        if (n >= cap) {
            return cap - 1;
        }
    }
    if (w > 0 && h > 0) {
        n += (size_t)snprintf(out + n, cap - n, "%s%ldx%ld", sep++ ? " " : ": ", w, h);
        if (n >= cap) {
            return cap - 1;
        }
    }
    if (sz[0]) {
        n += (size_t)snprintf(out + n, cap - n, "%s(%s)", sep++ ? " " : ": ", sz);
        if (n >= cap) {
            return cap - 1;
        }
    }
    if (n + 1 < cap) {
        out[n++] = ']';
        out[n] = '\0';
    } else {
        out[cap - 1] = '\0';
        n = cap - 1;
    }
    return n;
}

static int timg_emit_fallback(const char *fb, tui_lines *out) {
    char line[200];
    int len = snprintf(line, sizeof line, "\x1b[2m%s\x1b[0m", fb);
    if (len < 0) {
        return -1;
    }
    return tui_lines_add(out, line, (size_t)len < sizeof line ? (size_t)len : sizeof line - 1);
}

static int timg_add_meta_line(int kind, int role, int rows, int offset, int cols, const char *fb, const char *payload,
                              tui_lines *out) {
    char meta[256];
    int mlen = snprintf(meta, sizeof meta, "%s%d:%d:%d:%d:%d:%s\x1b\\", TIMG_META_PREFIX, kind, role, rows, offset, cols,
                        fb);
    if (mlen < 0) {
        return -1;
    }
    if ((size_t)mlen >= sizeof meta) {
        mlen = (int)(sizeof meta - 1);
    }
    if (!payload || !*payload) {
        return tui_lines_add(out, meta, (size_t)mlen);
    }
    {
        size_t plen = strlen(payload);
        char *buf = malloc((size_t)mlen + plen + 1);
        int rc;
        if (!buf) {
            return -1;
        }
        memcpy(buf, meta, (size_t)mlen);
        memcpy(buf + mlen, payload, plen + 1);
        rc = tui_lines_add(out, buf, (size_t)mlen + plen);
        free(buf);
        return rc;
    }
}

int tui_image_render(const unsigned char *data, size_t len, const char *mime, const char *filename, int term_cols,
                     int max_rows_cap, int cell_w, int cell_h, int protocol, int show_images, tui_lines *out) {
    pic_image info = {0};
    const char *sniffed = NULL;
    const char *eff_mime = mime;
    int inspect_rc = PIC_IMAGE_INVALID;
    int is_bmp = 0;
    long w = 0, h = 0;
    char fb[160];
    int max_cols, max_rows, cols = 1, rows = 1;

    if (!out) {
        return -1;
    }
    if (data && len) {
        sniffed = pic_image_sniff(data, len);
        info.data = data;
        info.len = len;
        inspect_rc = pic_image_inspect(&info, NULL, NULL, 0);
        if (inspect_rc == PIC_IMAGE_OK) {
            if (info.mime) {
                eff_mime = info.mime;
            }
            w = info.width;
            h = info.height;
        } else if (sniffed) {
            eff_mime = sniffed;
        }
        is_bmp = inspect_rc == PIC_IMAGE_UNSUPPORTED && sniffed && strcmp(sniffed, "image/bmp") == 0;
    }
    tui_image_fallback(eff_mime ? eff_mime : "image", w, h, len, filename, fb, sizeof fb);

    if (!show_images || protocol == TUI_IMG_NONE || !data || !len) {
        return timg_emit_fallback(fb, out);
    }
    if (inspect_rc != PIC_IMAGE_OK && !is_bmp) {
        return timg_emit_fallback(fb, out);
    }

    if (cell_w < 1) {
        cell_w = TIMG_DEFAULT_CELL_W;
    }
    if (cell_h < 1) {
        cell_h = TIMG_DEFAULT_CELL_H;
    }
    max_cols = term_cols > 2 ? term_cols - 2 : 1;
    if (max_cols > TIMG_MAX_COLS) {
        max_cols = TIMG_MAX_COLS;
    }
    max_rows = (int)ceil(((double)max_cols * (double)cell_w) / (double)cell_h);
    if (max_rows > TIMG_MAX_ROWS) {
        max_rows = TIMG_MAX_ROWS;
    }
    if (max_rows_cap > 0 && max_rows > max_rows_cap) {
        max_rows = max_rows_cap;
    }
    if (max_rows < 1) {
        max_rows = 1;
    }

    if (protocol == TUI_IMG_KITTY) {
        const unsigned char *png = data;
        size_t png_len = len;
        char *seq;
        unsigned id;
        int is_png = inspect_rc == PIC_IMAGE_OK && sniffed && strcmp(sniffed, "image/png") == 0;
        int px_scale = cell_w < 16 ? 2 : 1;
        int max_px_w = max_cols * cell_w * px_scale;
        int max_px_h = max_rows * cell_h * px_scale;

        if (max_px_w > TIMG_PREVIEW_MAX_PX) {
            max_px_w = TIMG_PREVIEW_MAX_PX;
        }
        if (max_px_h > TIMG_PREVIEW_MAX_PX) {
            max_px_h = TIMG_PREVIEW_MAX_PX;
        }
        if (!is_png || w > max_px_w || h > max_px_h) {
            int pw = 0, ph = 0;
            size_t scaled_len = 0;
            const unsigned char *scaled = timg_transcode_png(data, len, max_px_w, max_px_h, &scaled_len, &pw, &ph);
            if (scaled) {
                png = scaled;
                png_len = scaled_len;
                if (pw > 0 && ph > 0) {
                    w = pw;
                    h = ph;
                    tui_image_fallback(eff_mime ? eff_mime : "image", w, h, len, filename, fb, sizeof fb);
                }
            } else if (!is_png) {
                return timg_emit_fallback(fb, out);
            }
        }

        tui_image_fit_cells(w > 0 ? w : 800, h > 0 ? h : 600, cell_w, cell_h, max_cols, max_rows, 1, &cols, &rows);
        id = tui_image_next_id();
        seq = tui_image_encode_kitty(png, png_len, cols, rows, id);
        if (!seq) {
            return timg_emit_fallback(fb, out);
        }

        if (timg_add_meta_line(TUI_IMG_KITTY, 1, rows, 0, cols, fb, seq, out) != 0) {
            free(seq);
            return -1;
        }
        free(seq);
        for (int r = 1; r < rows; r++) {
            if (timg_add_meta_line(TUI_IMG_KITTY, 2, rows, r, cols, fb, NULL, out) != 0) {
                return -1;
            }
        }
        return 0;
    }

    if (protocol == TUI_IMG_ITERM2) {
        const unsigned char *raw = data;
        size_t raw_len = len;
        char *seq;

        if (is_bmp) {
            int pw = 0, ph = 0;
            const unsigned char *png = timg_transcode_png(data, len, 0, 0, &raw_len, &pw, &ph);
            if (!png) {
                return timg_emit_fallback(fb, out);
            }
            raw = png;
            if (pw > 0 && ph > 0) {
                w = pw;
                h = ph;
                tui_image_fallback(eff_mime ? eff_mime : "image", w, h, len, filename, fb, sizeof fb);
            }
        }

        tui_image_fit_cells(w > 0 ? w : 800, h > 0 ? h : 600, cell_w, cell_h, max_cols, max_rows, 0, &cols, &rows);
        seq = tui_image_encode_iterm2(raw, raw_len, cols, rows, filename);
        if (!seq) {
            return timg_emit_fallback(fb, out);
        }

        for (int r = 0; r < rows - 1; r++) {
            if (timg_add_meta_line(TUI_IMG_ITERM2, 2, rows, r, cols, fb, NULL, out) != 0) {
                free(seq);
                return -1;
            }
        }
        if (timg_add_meta_line(TUI_IMG_ITERM2, 1, rows, rows - 1, cols, fb, seq, out) != 0) {
            free(seq);
            return -1;
        }
        free(seq);
        return 0;
    }

    return timg_emit_fallback(fb, out);
}

/* ---- line inspection helpers ------------------------------------------- */

int tui_image_is_line(const char *line) {
    if (!line) {
        return 0;
    }
    if (strncmp(line, "\x1b_G", 3) == 0 || strncmp(line, "\x1b]1337;File=", 12) == 0) {
        return 1;
    }
    return strstr(line, "\x1b_G") != NULL || strstr(line, "\x1b]1337;File=") != NULL;
}

static int timg_parse_int(const char *s, const char **endp) {
    int v = 0;
    const char *p = s;
    while (*p >= '0' && *p <= '9') {
        if (v < 100000000) {
            v = v * 10 + (*p - '0');
        }
        p++;
    }
    if (endp) {
        *endp = p;
    }
    return p > s ? v : -1;
}

/* Parses an integer parameter named KEY followed by '=' inside a control segment up to STOP. */
static int timg_ctrl_int(const char *s, const char *stop, const char *key, char sep) {
    size_t klen = strlen(key);
    for (const char *p = s; p < stop; p++) {
        if ((p == s || p[-1] == sep) && (size_t)(stop - p) > klen + 1 && memcmp(p, key, klen) == 0 && p[klen] == '=') {
            return timg_parse_int(p + klen + 1, NULL);
        }
    }
    return -1;
}

int tui_image_line_meta(const char *line, tui_image_meta *meta) {
    const char *p, *st;
    if (!line || !meta) {
        return 0;
    }
    memset(meta, 0, sizeof *meta);

    if ((p = strstr(line, TIMG_META_PREFIX)) != NULL) {
        const char *q = p + (sizeof TIMG_META_PREFIX - 1);
        int kind, role, rows, offset, cols;
        st = strstr(q, "\x1b\\");
        if (st) {
            kind = timg_parse_int(q, &q);
            if (*q == ':') {
                role = timg_parse_int(q + 1, &q);
            } else {
                role = -1;
            }
            if (*q == ':') {
                rows = timg_parse_int(q + 1, &q);
            } else {
                rows = -1;
            }
            if (*q == ':') {
                offset = timg_parse_int(q + 1, &q);
            } else {
                offset = -1;
            }
            if (*q == ':') {
                cols = timg_parse_int(q + 1, &q);
            } else {
                cols = -1;
            }
            if (kind > 0 && (role == 1 || role == 2) && rows >= 1 && offset >= 0 && offset < rows && *q == ':') {
                size_t flen = (size_t)(st - (q + 1));
                if (flen >= sizeof meta->fallback) {
                    flen = sizeof meta->fallback - 1;
                }
                meta->kind = kind;
                meta->role = role;
                meta->rows = rows;
                meta->offset = offset;
                meta->cols = cols > 0 ? cols : 0;
                meta->id = 0;
                if (kind == TUI_IMG_KITTY && role == 1) {
                    const char *gp = strstr(st + 2, "\x1b_G");
                    if (gp) {
                        const char *semi = strchr(gp + 3, ';');
                        const char *stop = semi ? semi : line + strlen(line);
                        int id = timg_ctrl_int(gp + 3, stop, "i", ',');
                        if (id > 0) {
                            meta->id = (unsigned)id;
                        }
                    }
                }
                memcpy(meta->fallback, q + 1, flen);
                meta->fallback[flen] = '\0';
                return 1;
            }
        }
    }

    if ((p = strstr(line, "\x1b_G")) != NULL) {
        const char *semi = strchr(p + 3, ';');
        const char *stop = semi ? semi : line + strlen(line);
        int r = timg_ctrl_int(p + 3, stop, "r", ',');
        int c = timg_ctrl_int(p + 3, stop, "c", ',');
        int id = timg_ctrl_int(p + 3, stop, "i", ',');
        meta->kind = TUI_IMG_KITTY;
        meta->role = 1;
        meta->rows = r > 0 ? r : 1;
        meta->offset = 0;
        meta->cols = c > 0 ? c : 0;
        meta->id = id > 0 ? (unsigned)id : 0;
        (void)snprintf(meta->fallback, sizeof meta->fallback, "[Image]");
        return 1;
    }

    if ((p = strstr(line, "\x1b]1337;File=")) != NULL) {
        const char *colon = strchr(p + 12, ':');
        const char *stop = colon ? colon : line + strlen(line);
        int c = timg_ctrl_int(p + 12, stop, "width", ';');
        int r = timg_ctrl_int(p + 12, stop, "height", ';');
        int up = 0;
        if (p > line && p[-1] == 'A') {
            const char *q = p - 1;
            while (q > line && q[-1] >= '0' && q[-1] <= '9') {
                q--;
            }
            if (q >= line + 2 && q[-2] == '\x1b' && q[-1] == '[') {
                int v = timg_parse_int(q, NULL);
                if (v > 0) {
                    up = v;
                }
            }
        }
        meta->kind = TUI_IMG_ITERM2;
        meta->role = 1;
        meta->rows = up > 0 ? up + 1 : (r > 0 ? r : 1);
        meta->offset = meta->rows - 1;
        meta->cols = c > 0 ? c : 0;
        (void)snprintf(meta->fallback, sizeof meta->fallback, "[Image]");
        return 1;
    }

    return 0;
}
